// This file is a part of media_kit
// (https://github.com/media-kit/media-kit).
//
// Copyright © 2026 Predidit.
// All rights reserved.
// Use of this source code is governed by MIT license that can be found in the
// LICENSE file.

#ifndef MAILBOX_SWAP_CHAIN_H_
#define MAILBOX_SWAP_CHAIN_H_

#include <Windows.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <dxgi.h>
#include <wrl.h>

#include <atomic>
#include <cstdint>
#include <memory>

// Lock-free 4-slot mailbox of private render targets backed by a single
// persistent DXGI shared presentation texture.
//
// The producer hands ProducerTexture() to libmpv as the D3D11 render target of
// each frame. Four private (non-shared) BGRA8 textures track in-flight GPU work
// with per-slot ID3D11Fences so heavy shaders (e.g., Anime4K) never block
// Flutter's render thread.
//
// Flutter's Windows ExternalTextureD3d caches its ANGLE EGLSurface against a
// single |last_surface_handle_|. Rotating different DXGI shared handles across
// frames causes handle != last_surface_handle_ on every frame, forcing Flutter
// to destroy and recreate the EGLSurface (OpenSharedResource + eglBindTexImage)
// 24-60 times per second. To avoid that churn while preserving the non-blocking
// fence design, ProducerPromoteCompleted() runs BEFORE the next
// mpv_render_context_render() call: if the previous pending frame's fence is
// already GPU-complete (so the immediate-context GPU queue is drained), it
// copies that completed slot into the single persistent |present_texture_| and
// flushes. Otherwise it skips non-blockingly without touching |present_texture_|.
//
// mailbox_state_ is a single atomic<uint32_t>:
//   bits [1:0] = free_slot         (0-3): producer takes this for the next frame
//   bits [3:2] = completed_slot    (0-3): most recent fence-confirmed frame
//   bits [5:4] = pending_or_extra  (0-3): has_pending=1 → latest submitted frame
//                                          (fence may still be in-flight);
//                                          has_pending=0 → second free slot
//   bit  [6]   = has_pending            : 1 = a new frame is waiting to promote
//
// 4-slot invariant (all roles are always distinct):
//   has_pending=1: write_slot_(private) | free | pending | completed  = 4 slots
//   has_pending=0: write_slot_(private) | free | extra_free | completed = 4 slots
//
// Initial value 57u = 0b0_11_10_01:
//   has_pending=0, extra_free=3, completed=2, free=1, write_slot_=0 (private)
class MailboxSwapChain final {
 public:
  // device must outlive the returned mailbox.
  static HRESULT Create(ID3D11Device* device,
                        int32_t width,
                        int32_t height,
                        std::unique_ptr<MailboxSwapChain>* out);

  ~MailboxSwapChain();

  // Render target of the frame being produced, passed to libmpv as
  // mpv_d3d11_fbo::tex.  Borrowed pointer, valid until the next
  // ProducerCommit() or Resize().  Producer thread only.
  ID3D11Texture2D* ProducerTexture() const {
    return slots_[write_slot_].texture.Get();
  }

  // Called from the producer thread BEFORE mpv_render_context_render submits
  // the next frame. Non-blockingly polls the previous pending frame's fence; if
  // already GPU-complete, copies it into |present_texture_| + Flush() while the
  // immediate-context queue is empty and promotes it to completed. Returns true
  // if |present_texture_| was updated.
  bool ProducerPromoteCompleted();

  // Called from the producer thread after mpv_render_context_render returns.
  // Signals the current write_slot_ fence and publishes write_slot_ as the new
  // pending frame.
  void ProducerCommit();

  // Called from the consumer thread (Flutter GpuSurfaceTexture callback).
  // Returns the persistent DXGI shared HANDLE of |present_texture_| via a
  // single atomic acquire load — no CAS, no fence poll, no flush, no stall.
  HANDLE ConsumerAcquire();

  // Recreates all texture slots and |present_texture_| at the new dimensions.
  // Must only be called from the producer thread with no active consumer.
  HRESULT Resize(int32_t width, int32_t height);

  // Returns the persistent DXGI shared HANDLE without advancing mailbox state.
  // Safe to call before the consumer thread starts.
  HANDLE ReadHandleSnapshot() const {
    return present_shared_handle_.load(std::memory_order_acquire);
  }

  int32_t width() const { return width_; }
  int32_t height() const { return height_; }

 private:
  MailboxSwapChain() = default;

  MailboxSwapChain(const MailboxSwapChain&) = delete;
  MailboxSwapChain& operator=(const MailboxSwapChain&) = delete;

  HRESULT AllocateSlots();
  void ReleaseSlots();

  struct TextureSlot {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    Microsoft::WRL::ComPtr<ID3D11Fence> fence;
    uint64_t fence_value = 0;
  };

  ID3D11Device* device_ = nullptr;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext4> context4_;

  int32_t width_ = 1;
  int32_t height_ = 1;

  TextureSlot slots_[4];

  // Single persistent DXGI shared texture exported to Flutter for the lifetime
  // of the current (width_, height_).
  Microsoft::WRL::ComPtr<ID3D11Texture2D> present_texture_;
  std::atomic<HANDLE> present_shared_handle_{nullptr};

  // Lock-free mailbox state — see bit-field comment at top of class.
  // Initial value 57u = 0b0_11_10_01.
  std::atomic<uint32_t> mailbox_state_{57u};

  int write_slot_ = 0;  // producer-private
};

#endif  // MAILBOX_SWAP_CHAIN_H_