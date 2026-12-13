/*
 * libdxmt-native — the single native image.
 *
 * The D3D11/DXGI/D3D10 modules and the Metal backend are all linked into
 * this one dylib, so its exported entry points are theirs; nothing is
 * forwarded at runtime.
 *
 * Each module normally defines its own Logger instance, one log file per
 * DLL.  Those definitions are compiled out here (DXMT_NATIVE), leaving this
 * as the single definition for the whole image.
 */

#include "log/log.hpp"
#include "dxmt_native.h"
#include "../d3d11/d3d11_resource.hpp"
#include "../d3d11/d3d11_interfaces.hpp"
#include "../d3d11/d3d11_fence.hpp"

#include <directx-native/dxn_log.h>

namespace dxmt {

Logger Logger::s_instance("dxmt.log");

namespace {

/* directx-native's diagnostics (events, shm) land in the same log. */
void
dxn_log_forward(dxn_log_level level, const char *message, void *) {
  switch (level) {
  case DXN_LOG_ERROR: Logger::err(message); break;
  case DXN_LOG_WARN: Logger::warn(message); break;
  case DXN_LOG_INFO: Logger::info(message); break;
  default: Logger::debug(message); break;
  }
}

[[maybe_unused]] const bool dxn_log_installed = (dxn_set_log_callback(dxn_log_forward, nullptr), true);

} // namespace

} // namespace dxmt

/* The embedder API's events are directx-native's, under the dxmt_ prefix. */
extern "C" void *
dxmt_event_create(int manual_reset, int initial_state) {
  return dxn_event_create(manual_reset, initial_state);
}

extern "C" void
dxmt_event_close(void *handle) {
  dxn_event_close(handle);
}

extern "C" int
dxmt_event_dup_fd(void *handle) {
  return dxn_event_dup_fd(handle);
}

extern "C" dxn_wait_status
dxmt_event_wait(void *handle, uint64_t timeout_ns) {
  return dxn_event_wait(handle, timeout_ns);
}

extern "C" DXN_DEFINE_NATIVE_ABI_VERSION(dxmt_)

extern "C" int32_t
dxmt_d3d11_buffer_bind_external_fd(void *d3d11_buffer, int fd, uint64_t backing_length, uint32_t cookie) {
  if (!d3d11_buffer)
    return (int32_t)E_INVALIDARG;
  /* No exception may reach the caller, which is C. */
  try {
    return (int32_t)dxmt::GetResourceCommon(static_cast<ID3D11Resource *>(d3d11_buffer))
        ->bindDynamicBufferExternalFd(fd, backing_length, cookie);
  } catch (...) {
    return (int32_t)E_OUTOFMEMORY;
  }
}

extern "C" int
dxmt_d3d11_buffer_external_cookie(void *d3d11_buffer, const void *mapped_ptr, uint32_t *out_cookie) {
  if (!d3d11_buffer)
    return -1;
  return dxmt::GetResourceCommon(static_cast<ID3D11Resource *>(d3d11_buffer))
                 ->dynamicBufferExternalCookie(const_cast<void *>(mapped_ptr), out_cookie)
             ? 0
             : -1;
}

extern "C" int32_t
dxmt_d3d11_context_blt(
    void *d3d11_context, void *dst_resource, uint32_t dst_subresource, const dxn_rect *dst_rect, void *src_resource,
    uint32_t src_subresource, const dxn_rect *src_rect, uint32_t filter, uint32_t rotation
) {
  if (!d3d11_context || !dst_resource || !src_resource)
    return (int32_t)E_INVALIDARG;
  IMTLD3D11ContextExt2 *ext = nullptr;
  if (FAILED(static_cast<ID3D11DeviceContext *>(d3d11_context)
                 ->QueryInterface(__uuidof(IMTLD3D11ContextExt2), reinterpret_cast<void **>(&ext))) ||
      !ext)
    return (int32_t)E_INVALIDARG; /* not a context of this library: outside the contract */
  RECT dr, sr;
  if (dst_rect)
    dr = RECT{dst_rect->left, dst_rect->top, dst_rect->right, dst_rect->bottom};
  if (src_rect)
    sr = RECT{src_rect->left, src_rect->top, src_rect->right, src_rect->bottom};
  const HRESULT hr = ext->Blt(
      static_cast<ID3D11Resource *>(dst_resource), dst_subresource, dst_rect ? &dr : nullptr,
      static_cast<ID3D11Resource *>(src_resource), src_subresource, src_rect ? &sr : nullptr,
      static_cast<MTL_BLT_FILTER>(filter), static_cast<DXGI_MODE_ROTATION>(rotation)
  );
  ext->Release();
  return (int32_t)hr;
}

extern "C" int32_t
dxmt_d3d11_fence_signal(void *d3d11_fence, uint64_t value) {
  if (!d3d11_fence)
    return (int32_t)E_INVALIDARG;
  /* Every ID3D11Fence of this library is an MTLD3D11Fence over the
   * MTLSharedEvent which its Wait and Signal encode; the embedder passes
   * only fences of this library.  The read and the set are one step for
   * every other raise of the fence; the event itself (newSharedEvent) never
   * goes down, so a GPU Signal landing between them is kept. */
  auto fence = static_cast<dxmt::MTLD3D11Fence *>(static_cast<ID3D11Fence *>(d3d11_fence));
  std::lock_guard<dxmt::mutex> lock(fence->signal_mutex);
  if (value > fence->event.signaledValue())
    fence->event.signalValue(value);
  return (int32_t)S_OK;
}
