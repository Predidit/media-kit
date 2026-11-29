// This file is a part of media_kit
// (https://github.com/media-kit/media-kit).
//
// Copyright © 2026 Predidit.
// All rights reserved.
// Use of this source code is governed by MIT license that can be found in the
// LICENSE file.

#include "mailbox_swap_chain.h"

#include <iostream>
#include <new>

MailboxSwapChain::~MailboxSwapChain() {
  ReleaseSlots();
}

HRESULT MailboxSwapChain::Create(ID3D11Device* device,
                                  int32_t width,
                                  int32_t height,
                                  std::unique_ptr<MailboxSwapChain>* out) {
  if (!device || !out) return E_INVALIDARG;

  std::unique_ptr<MailboxSwapChain> p(new (std::nothrow) MailboxSwapChain());
  if (!p) return E_OUTOFMEMORY;

  p->device_ = device;
  p->width_ = (width > 0) ? width : 1;
  p->height_ = (height > 0) ? height : 1;

  {
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
    device->GetImmediateContext(&ctx);
    const HRESULT hr2 = ctx.As(&p->context4_);
    if (FAILED(hr2)) {
      std::cout << "media_kit: MailboxSwapChain: ID3D11DeviceContext4 not available "
                   "(hr=0x" << std::hex << hr2 << std::dec << ")" << std::endl;
      return hr2;
    }
  }

  const HRESULT hr = p->AllocateSlots();
  if (FAILED(hr)) {
    return hr;
  }

  *out = std::move(p);
  return S_OK;
}

bool MailboxSwapChain::ProducerPromoteCompleted() {
  uint32_t snap = mailbox_state_.load(std::memory_order_acquire);
  if (!(snap & (1u << 6))) {  // !has_pending
    return false;
  }

  const int pend = static_cast<int>((snap >> 4) & 0x3u);
  const int comp = static_cast<int>((snap >> 2) & 0x3u);
  const int fr   = static_cast<int>( snap        & 0x3u);
  if (!slots_[pend].fence ||
      slots_[pend].fence->GetCompletedValue() < slots_[pend].fence_value) {
    // Previous frame is still in flight on the GPU (e.g., heavy shaders like
    // Anime4K). Leave |present_texture_| untouched so Flutter is never stalled.
    return false;
  }

  // |pend| is the most recently submitted frame on |context4_|, and D3D11
  // immediate-context commands execute in FIFO order. Its completed fence
  // guarantees all prior GPU work on |context4_| has drained, so this
  // intra-device CopyResource() + Flush() never queues behind heavy shaders
  // from the next frame.
  if (context4_ && present_texture_ && slots_[pend].texture) {
    context4_->CopyResource(present_texture_.Get(),
                            slots_[pend].texture.Get());
    context4_->Flush();
  }

  // Combined promotion CAS on mailbox_state_:
  //   (has_pending=1, pending=P, completed=C, free=F)
  //   → (has_pending=0, extra=C, completed=P, free=F)
  const uint32_t snap_desired =
      (static_cast<uint32_t>(comp) << 4) |
      (static_cast<uint32_t>(pend) << 2) |
      static_cast<uint32_t>(fr);
  return mailbox_state_.compare_exchange_strong(
      snap, snap_desired,
      std::memory_order_acq_rel,
      std::memory_order_relaxed);
}

void MailboxSwapChain::ProducerCommit() {
  auto& ws = slots_[write_slot_];
  context4_->Signal(ws.fence.Get(), ++ws.fence_value);

  // Desired state:
  //   has_pending = 1
  //   pending     = write_slot_          (new latest frame)
  //   completed   = old completed_slot   (unchanged)
  //   free        = old pending_or_extra (recycled: was old pending or extra_free)
  //
  // new write_slot_ (producer-private) = old free_slot.
  uint32_t expected = mailbox_state_.load(std::memory_order_relaxed);
  while (true) {
    const int old_free      = static_cast<int>( expected        & 0x3u);
    const int old_completed = static_cast<int>((expected >> 2)  & 0x3u);
    const int old_poe       = static_cast<int>((expected >> 4)  & 0x3u);
    const uint32_t desired =
        (1u << 6) |
        (static_cast<uint32_t>(write_slot_)   << 4) |
        (static_cast<uint32_t>(old_completed) << 2) |
        static_cast<uint32_t>(old_poe);
    if (mailbox_state_.compare_exchange_weak(
            expected, desired,
            std::memory_order_release,
            std::memory_order_relaxed)) {
      write_slot_ = old_free;
      break;
    }
  }
}

HANDLE MailboxSwapChain::ConsumerAcquire() {
  return present_shared_handle_.load(std::memory_order_acquire);
}

HRESULT MailboxSwapChain::Resize(int32_t width, int32_t height) {
  ReleaseSlots();
  width_ = (width > 0) ? width : 1;
  height_ = (height > 0) ? height : 1;
  mailbox_state_.store(57u, std::memory_order_relaxed);
  write_slot_ = 0;
  return AllocateSlots();
}

HRESULT MailboxSwapChain::AllocateSlots() {
  Microsoft::WRL::ComPtr<ID3D11Device5> device5;
  {
    const HRESULT hr =
        device_->QueryInterface(__uuidof(ID3D11Device5), (void**)&device5);
    if (FAILED(hr)) {
      std::cout << "media_kit: MailboxSwapChain: ID3D11Device5 not available "
                   "(hr=0x" << std::hex << hr << std::dec << ")" << std::endl;
      return hr;
    }
  }

  D3D11_TEXTURE2D_DESC desc = {};
  desc.Width = static_cast<UINT>(width_);
  desc.Height = static_cast<UINT>(height_);
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.SampleDesc.Quality = 0;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  desc.CPUAccessFlags = 0;
  desc.MiscFlags = 0;

  for (int i = 0; i < 4; ++i) {
    HRESULT hr = device_->CreateTexture2D(&desc, nullptr, &slots_[i].texture);
    if (FAILED(hr)) {
      std::cout << "media_kit: MailboxSwapChain: CreateTexture2D slot " << i
                << " failed (hr=0x" << std::hex << hr << std::dec << ")"
                << std::endl;
      ReleaseSlots();
      return hr;
    }

    hr = device5->CreateFence(0, D3D11_FENCE_FLAG_NONE,
                              __uuidof(ID3D11Fence),
                              (void**)&slots_[i].fence);
    if (FAILED(hr)) {
      std::cout << "media_kit: MailboxSwapChain: CreateFence slot " << i
                << " failed (hr=0x" << std::hex << hr << std::dec << ")"
                << std::endl;
      ReleaseSlots();
      return hr;
    }
    slots_[i].fence_value = 0;
  }

  D3D11_TEXTURE2D_DESC present_desc = desc;
  present_desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;

  HRESULT hr =
      device_->CreateTexture2D(&present_desc, nullptr, &present_texture_);
  if (FAILED(hr)) {
    std::cout << "media_kit: MailboxSwapChain: CreateTexture2D present slot "
                 "failed (hr=0x"
              << std::hex << hr << std::dec << ")" << std::endl;
    ReleaseSlots();
    return hr;
  }

  Microsoft::WRL::ComPtr<IDXGIResource> resource;
  hr = present_texture_.As(&resource);
  if (FAILED(hr)) {
    std::cout << "media_kit: MailboxSwapChain: As<IDXGIResource> failed (hr=0x"
              << std::hex << hr << std::dec << ")" << std::endl;
    ReleaseSlots();
    return hr;
  }

  HANDLE shared_handle = nullptr;
  hr = resource->GetSharedHandle(&shared_handle);
  if (FAILED(hr)) {
    std::cout << "media_kit: MailboxSwapChain: GetSharedHandle failed (hr=0x"
              << std::hex << hr << std::dec << ")" << std::endl;
    ReleaseSlots();
    return hr;
  }

  present_shared_handle_.store(shared_handle, std::memory_order_release);
  return S_OK;
}

void MailboxSwapChain::ReleaseSlots() {
  present_shared_handle_.store(nullptr, std::memory_order_release);
  present_texture_.Reset();
  for (auto& slot : slots_) {
    slot.texture.Reset();
    slot.fence.Reset();
    slot.fence_value = 0;
  }
}