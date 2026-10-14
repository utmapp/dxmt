/*
 * dxmt-native embedder API.
 *
 *  - dxmt_event_*: directx-native's Win32-style events (dxn_event.h),
 *    kqueue-backed, whose dup_fd() view is a pipe fd that survives
 *    SCM_RIGHTS.  create / close / dup_fd are the embedder API
 *    (dxn_embedder.h); wait is for native apps that block on one.
 *  - dxn_shared_texture (dxn_shared.h): the descriptor that
 *    IDXGIResource::GetSharedHandle returns a pointer to and
 *    ID3D11Device::OpenSharedResource accepts (see
 *    src/d3d11/d3d11_texture_shared_native.cpp).
 *  - dxmt_native_abi_version: the DXN_ABI_VERSION this image was built
 *    with (dxn_embedder.h).
 */

#ifndef DXMT_NATIVE_H
#define DXMT_NATIVE_H

#include <stdint.h>

#include <directx-native/dxn_embedder.h>
#include <directx-native/dxn_event.h>
#include <directx-native/dxn_shared.h>

#ifdef __cplusplus
extern "C" {
#endif

/* == Win32-style events ==================================================== */

/* Create a Win32-style event. Returns an opaque handle to pass wherever the
 * D3D API takes an event HANDLE (ID3D11Fence::SetEventOnCompletion). */
void* dxmt_event_create(int manual_reset, int initial_state);
void  dxmt_event_close(void* handle);
/* A NEW poll(2)-able fd mirroring the event's signaled state; survives
 * SCM_RIGHTS to another process. Caller closes it. */
int   dxmt_event_dup_fd(void* handle);
/* WaitForSingleObject on one of these events. */
dxn_wait_status dxmt_event_wait(void* handle, uint64_t timeout_ns);

uint32_t dxmt_native_abi_version(void);

#ifdef __cplusplus
}
#endif

#endif /* DXMT_NATIVE_H */
