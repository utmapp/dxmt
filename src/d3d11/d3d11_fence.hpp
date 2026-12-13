#pragma once
#include "d3d11_device.hpp"
#include "util_d3dkmt.h"
#include <atomic>

namespace dxmt {

struct MTLD3D11Fence : public ID3D11Fence {
  WMT::Reference<WMT::SharedEvent> event;
  D3DKMT_HANDLE local_kmt = 0;
  /* The device queue's event, and the value it reaches once the last
   * ID3D11DeviceContext4::Signal of this fence has run: no GPU raise of
   * `event` is queued past it. */
  WMT::Reference<WMT::SharedEvent> queue_event;
  std::atomic<uint64_t> queue_value_after_signals = 0;
  /* Serializes the CPU raises of the event (dxmt_d3d11_fence_signal). */
  dxmt::mutex signal_mutex;
};

HRESULT
CreateFence(MTLD3D11Device *pDevice, UINT64 InitialValue,
            D3D11_FENCE_FLAG Flags, REFIID riid, void **ppFence);

HRESULT
OpenSharedFence(MTLD3D11Device *pDevice, HANDLE hResource,
                REFIID riid, void **ppFence);

} // namespace dxmt