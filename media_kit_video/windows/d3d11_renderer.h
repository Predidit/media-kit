// This file is a part of media_kit
// (https://github.com/media-kit/media-kit).
//
// Copyright © Predidit.
// All rights reserved.
// Use of this source code is governed by MIT license that can be found in the
// LICENSE file.

#ifndef D3D11_RENDERER_H_
#define D3D11_RENDERER_H_

#include <Windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <dxgi1_2.h>
#include <wrl.h>

#include <cstdint>
#include <iostream>
#include <memory>

#include "mailbox_swap_chain.h"
#include "utils.h"

// D3D11Renderer creates a D3D11 device and owns a MailboxSwapChain that
// implements the lock-free 4-slot fence-gated mailbox between the libmpv
// rendering thread (producer) and Flutter's render thread (consumer), backed
// by a single persistent DXGI shared presentation texture.
//
// Before each mpv_render_context_render() call, ProducerPromoteCompleted()
// non-blockingly polls the previous pending slot's fence; if already
// GPU-complete (so the immediate-context queue is drained), it copies that
// slot into the persistent shared texture and flushes. ProducerCommit() then
// signals the new write slot's fence and publishes it as pending. Flutter's
// GpuSurfaceTexture callback calls ConsumerAcquire() to receive the constant
// DXGI shared HANDLE so ExternalTextureD3d reuses its cached EGLSurface instead
// of recreating it on every frame.
class D3D11Renderer {
 public:
  int32_t width() const { return width_; }
  int32_t height() const { return height_; }

  // Raw device pointer used by VideoOutput to populate mpv_d3d11_init_params.
  ID3D11Device* device() const { return d3d_11_device_.Get(); }

  // Mailbox slot the next frame must be rendered into, passed to mpv as
  // mpv_d3d11_fbo::tex.  Borrowed pointer, valid until the next
  // ProducerCommit() or SetSize().  Producer thread only.
  ID3D11Texture2D* render_target() const {
    return mailbox_swap_chain_ ? mailbox_swap_chain_->ProducerTexture()
                               : nullptr;
  }

  // |flutter_adapter| is the IDXGIAdapter* returned by
  // FlutterDesktopViewGetGraphicsAdapter.  When non-null the D3D11 device is
  // created on exactly that adapter so the plugin always shares the same GPU
  // as the Flutter compositor.  Pass nullptr to fall back to the legacy
  // heuristic (hardware default on Win10+, adapter 0 on older Windows).
  explicit D3D11Renderer(int32_t width, int32_t height,
                         IDXGIAdapter* flutter_adapter = nullptr);
  ~D3D11Renderer();

  // Recreates the mailbox slots at the new dimensions.
  // Must be called from the producer thread only.
  void SetSize(int32_t width, int32_t height);

  // Called from the producer thread BEFORE mpv_render_context_render submits
  // the next frame. Non-blockingly promotes the previous pending frame into
  // the persistent shared presentation texture if its GPU fence is complete.
  bool ProducerPromoteCompleted();

  // Called from the producer thread (mpv thread pool) after
  // mpv_render_context_render returns. Signals the current write slot's fence
  // and publishes it as the new pending frame.
  void ProducerCommit();

  // Called from the consumer thread (Flutter GpuSurfaceTexture callback).
  // Returns the persistent DXGI shared HANDLE for the current dimensions.
  HANDLE ConsumerAcquire();

  // Returns the DXGI shared HANDLE for the current read slot without
  // advancing mailbox state.  Used once during texture registration before
  // the consumer thread starts.
  HANDLE ReadHandleSnapshot() const;

 private:
  bool CreateD3D11Device(IDXGIAdapter* flutter_adapter);
  bool CreateMailbox();

  int32_t width_ = 1;
  int32_t height_ = 1;

  Microsoft::WRL::ComPtr<ID3D11Device> d3d_11_device_;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> d3d_11_device_context_;

  std::unique_ptr<MailboxSwapChain> mailbox_swap_chain_;

  static int instance_count_;
};

#endif  // D3D11_RENDERER_H_