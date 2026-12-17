/*
 * Offscreen D3D11 smoke suite for libdxmt-native.
 *
 * Runs the same binary on macOS and on the headless Apple platforms (iOS,
 * tvOS, ...): no swapchain, no window -- every test renders or computes into
 * ordinary resources and reads the result back through a STAGING copy.
 *
 * Output is line-oriented so runs are diffable across platforms:
 *   [PASS]/[FAIL] <test>: <detail>
 *   [CRC] <test>.<image> = <crc32>      -- payload for cross-platform compare
 *   [INFO] ...                          -- environment, never compared
 * A summary line ends the run.  Exit code is the number of failures.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_4.h>

#include <atomic>
#include <cinttypes>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "shaders_dxbc.h"

extern "C" {
struct blt_rect {
  int32_t left, top, right, bottom;
};
int32_t dxmt_d3d11_context_blt(
    void *d3d11_context, void *dst_resource, uint32_t dst_subresource, const blt_rect *dst_rect, void *src_resource,
    uint32_t src_subresource, const blt_rect *src_rect, uint32_t filter, uint32_t rotation
);
void *dxmt_event_create(int manual_reset, int initial_state);
void dxmt_event_close(void *);
int dxmt_event_wait(void *, uint64_t timeout_ns);
int dxmt_event_dup_fd(void *);
int32_t dxmt_d3d11_buffer_bind_external_fd(void *, int fd, uint64_t backing_length, uint32_t cookie);
int dxmt_d3d11_buffer_external_cookie(void *, void *mapped_ptr, uint32_t *out_cookie);
int32_t dxmt_d3d11_fence_signal(void *d3d11_fence, uint64_t value);
}
#include <sys/mman.h>

static FILE *g_out = nullptr;
static int g_fails = 0;
static int g_passes = 0;

static void
emit(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  char line[1024];
  vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  fprintf(g_out, "%s\n", line);
  fflush(g_out);
  if (g_out != stdout) {
    fprintf(stdout, "%s\n", line);
    fflush(stdout);
  }
}

#define CHECK(test, cond, ...)                                                                                         \
  do {                                                                                                                 \
    if (cond) {                                                                                                        \
      g_passes++;                                                                                                      \
      emit("[PASS] %s: %s", test, #cond);                                                                              \
    } else {                                                                                                           \
      g_fails++;                                                                                                       \
      emit("[FAIL] %s: %s", test, #cond);                                                                              \
      __VA_ARGS__;                                                                                                     \
    }                                                                                                                  \
  } while (0)

#define CHECK_HR(test, expr)                                                                                           \
  do {                                                                                                                 \
    HRESULT hr_ = (expr);                                                                                              \
    if (SUCCEEDED(hr_)) {                                                                                              \
      g_passes++;                                                                                                      \
      emit("[PASS] %s: %s", test, #expr);                                                                              \
    } else {                                                                                                           \
      g_fails++;                                                                                                       \
      emit("[FAIL] %s: %s -> hr=0x%08x", test, #expr, (unsigned)hr_);                                                  \
      return;                                                                                                          \
    }                                                                                                                  \
  } while (0)

static uint32_t
crc32_of(const void *data, size_t len) {
  static uint32_t table[256];
  static bool init = false;
  if (!init) {
    for (uint32_t i = 0; i < 256; i++) {
      uint32_t c = i;
      for (int k = 0; k < 8; k++)
        c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
      table[i] = c;
    }
    init = true;
  }
  uint32_t crc = 0xFFFFFFFFu;
  const uint8_t *p = (const uint8_t *)data;
  while (len--)
    crc = table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
  return crc ^ 0xFFFFFFFFu;
}

template <typename T> struct Com {
  T *p = nullptr;
  ~Com() {
    if (p)
      p->Release();
  }
  T *operator->() const { return p; }
  T **operator&() { return &p; }
  operator T *() const { return p; }
  explicit operator bool() const { return p != nullptr; }
};

struct Vertex {
  float pos[2];
  float uv[2];
  float color[4];
};

static const D3D11_INPUT_ELEMENT_DESC kLayout[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
};

/* Shared state for the render tests */
struct Ctx {
  Com<ID3D11Device> device;
  Com<ID3D11DeviceContext> ctx;
  D3D_FEATURE_LEVEL fl = (D3D_FEATURE_LEVEL)0;
};

static bool
create_device(Ctx &c) {
  const D3D_FEATURE_LEVEL levels[] = {
      D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0
  };
  HRESULT hr = D3D11CreateDevice(
      nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 4, D3D11_SDK_VERSION, &c.device, &c.fl, &c.ctx
  );
  if (FAILED(hr)) {
    emit("[FAIL] device_create: D3D11CreateDevice -> hr=0x%08x", (unsigned)hr);
    g_fails++;
    return false;
  }
  return true;
}

/* Copy any Texture2D to a fresh STAGING twin and map it. Returns tightly
 * packed bytes (pitch removed). */
static std::vector<uint8_t>
readback_tex2d(Ctx &c, ID3D11Texture2D *tex, UINT subresource, UINT bytes_per_pixel) {
  D3D11_TEXTURE2D_DESC desc;
  tex->GetDesc(&desc);
  desc.Usage = D3D11_USAGE_STAGING;
  desc.BindFlags = 0;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  desc.MiscFlags = 0;
  Com<ID3D11Texture2D> staging;
  if (FAILED(c.device->CreateTexture2D(&desc, nullptr, &staging)))
    return {};
  c.ctx->CopyResource(staging, tex);
  D3D11_MAPPED_SUBRESOURCE map = {};
  if (FAILED(c.ctx->Map(staging, subresource, D3D11_MAP_READ, 0, &map)))
    return {};
  UINT mip = subresource % desc.MipLevels;
  UINT w = desc.Width >> mip ? desc.Width >> mip : 1;
  UINT h = desc.Height >> mip ? desc.Height >> mip : 1;
  std::vector<uint8_t> out(w * h * bytes_per_pixel);
  for (UINT y = 0; y < h; y++)
    memcpy(&out[y * w * bytes_per_pixel], (uint8_t *)map.pData + y * map.RowPitch, w * bytes_per_pixel);
  c.ctx->Unmap(staging, subresource);
  return out;
}

static std::vector<uint8_t>
readback_buffer(Ctx &c, ID3D11Buffer *buf) {
  D3D11_BUFFER_DESC desc;
  buf->GetDesc(&desc);
  desc.Usage = D3D11_USAGE_STAGING;
  desc.BindFlags = 0;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  desc.MiscFlags = 0;
  desc.StructureByteStride = 0;
  Com<ID3D11Buffer> staging;
  if (FAILED(c.device->CreateBuffer(&desc, nullptr, &staging)))
    return {};
  c.ctx->CopyResource(staging, buf);
  D3D11_MAPPED_SUBRESOURCE map = {};
  if (FAILED(c.ctx->Map(staging, 0, D3D11_MAP_READ, 0, &map)))
    return {};
  std::vector<uint8_t> out((uint8_t *)map.pData, (uint8_t *)map.pData + desc.ByteWidth);
  c.ctx->Unmap(staging, 0);
  return out;
}

static bool
px_eq(const std::vector<uint8_t> &img, UINT w, UINT x, UINT y, uint8_t r, uint8_t g, uint8_t b, uint8_t a, int tol) {
  const uint8_t *p = &img[(y * w + x) * 4];
  return abs(p[0] - r) <= tol && abs(p[1] - g) <= tol && abs(p[2] - b) <= tol && abs(p[3] - a) <= tol;
}

static void
log_px(const std::vector<uint8_t> &img, UINT w, UINT x, UINT y, const char *tag) {
  const uint8_t *p = &img[(y * w + x) * 4];
  emit("[INFO]   %s px(%u,%u) = %u,%u,%u,%u", tag, x, y, p[0], p[1], p[2], p[3]);
}

/* ============================ tests ============================ */

static void
test_device_info(Ctx &c) {
  const char *T = "device_info";
  emit("[INFO] feature_level = 0x%x", c.fl);
  CHECK(T, c.fl >= D3D_FEATURE_LEVEL_11_0);

  Com<IDXGIDevice> dxgi_dev;
  CHECK_HR(T, c.device->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi_dev));
  Com<IDXGIAdapter> adapter;
  CHECK_HR(T, dxgi_dev->GetAdapter(&adapter));
  DXGI_ADAPTER_DESC ad = {};
  CHECK_HR(T, adapter->GetDesc(&ad));
  char name[129] = {};
  for (int i = 0; i < 128 && ad.Description[i]; i++)
    name[i] = (char)(ad.Description[i] < 128 ? ad.Description[i] : '?');
  emit("[INFO] adapter = '%s' vid=0x%04x vram=%zu MB", name, ad.VendorId, (size_t)(ad.DedicatedVideoMemory >> 20));

  D3D11_FEATURE_DATA_THREADING th = {};
  CHECK_HR(T, c.device->CheckFeatureSupport(D3D11_FEATURE_THREADING, &th, sizeof(th)));
  emit("[INFO] threading: concurrent_creates=%d command_lists=%d", th.DriverConcurrentCreates, th.DriverCommandLists);

  Com<ID3D11Device5> dev5;
  CHECK(T, SUCCEEDED(c.device->QueryInterface(__uuidof(ID3D11Device5), (void **)&dev5)));
}

static void
test_format_support(Ctx &c) {
  const char *T = "format_support";
  struct {
    DXGI_FORMAT fmt;
    const char *name;
    UINT required; /* 0 = informational */
  } formats[] = {
      {DXGI_FORMAT_R8G8B8A8_UNORM, "RGBA8", D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_RENDER_TARGET},
      {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, "RGBA8_SRGB", D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_RENDER_TARGET},
      {DXGI_FORMAT_B8G8R8A8_UNORM, "BGRA8", D3D11_FORMAT_SUPPORT_TEXTURE2D},
      {DXGI_FORMAT_R32G32B32A32_FLOAT, "RGBA32F", D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_RENDER_TARGET},
      {DXGI_FORMAT_R16G16B16A16_FLOAT, "RGBA16F", D3D11_FORMAT_SUPPORT_TEXTURE2D},
      {DXGI_FORMAT_D32_FLOAT, "D32F", D3D11_FORMAT_SUPPORT_DEPTH_STENCIL},
      {DXGI_FORMAT_D24_UNORM_S8_UINT, "D24S8", D3D11_FORMAT_SUPPORT_DEPTH_STENCIL},
      {DXGI_FORMAT_BC1_UNORM, "BC1", 0},
      {DXGI_FORMAT_BC3_UNORM, "BC3", 0},
      {DXGI_FORMAT_BC7_UNORM, "BC7", 0},
  };
  for (auto &f : formats) {
    UINT support = 0;
    HRESULT hr = c.device->CheckFormatSupport(f.fmt, &support);
    emit("[INFO] format %s: hr=0x%08x support=0x%08x", f.name, (unsigned)hr, support);
    if (f.required) {
      char tn[64];
      snprintf(tn, sizeof(tn), "%s.%s", T, f.name);
      CHECK(tn, SUCCEEDED(hr) && (support & f.required) == f.required);
    }
  }
}

/* A typed UAV of B8G8R8A8_UNORM is written as a texture, so the format
 * has UAV_TYPED_STORE (one bit for textures and buffers alike); its X8
 * and sRGB variants allow none.  Metal's texture buffers only read BGRA8,
 * so a typed buffer UAV of it is refused, where one of R8G8B8A8_UNORM is
 * made.  No typed UAV load of BGRA8 either: Metal documents no read_write
 * BGRA8Unorm texture. */
static void
test_format_support2(Ctx &c) {
  const char *T = "format_support2";
  D3D11_FEATURE_DATA_FORMAT_SUPPORT2 a = {DXGI_FORMAT_B8G8R8A8_UNORM, 0};
  D3D11_FEATURE_DATA_FORMAT_SUPPORT2 x = {DXGI_FORMAT_B8G8R8X8_UNORM, 0};
  D3D11_FEATURE_DATA_FORMAT_SUPPORT2 s = {DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, 0};
  CHECK_HR(T, c.device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &a, sizeof(a)));
  CHECK_HR(T, c.device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &x, sizeof(x)));
  CHECK_HR(T, c.device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &s, sizeof(s)));
  emit("[INFO] format_support2 bgra8=0x%08x bgrx8=0x%08x bgra8_srgb=0x%08x", a.OutFormatSupport2,
       x.OutFormatSupport2, s.OutFormatSupport2);
  CHECK(T, (a.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0);
  CHECK(T, (x.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE) == 0);
  CHECK(T, (s.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE) == 0);
  CHECK(T, ((a.OutFormatSupport2 | x.OutFormatSupport2 | s.OutFormatSupport2) &
            D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD) == 0);
  D3D11_FEATURE_DATA_FORMAT_SUPPORT2 r = {DXGI_FORMAT_R8G8B8A8_UNORM, 0};
  CHECK_HR(T, c.device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &r, sizeof(r)));
  CHECK(T, (r.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0);

  D3D11_BUFFER_DESC bd = {};
  bd.ByteWidth = 256;
  bd.Usage = D3D11_USAGE_DEFAULT;
  bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
  Com<ID3D11Buffer> buf;
  CHECK_HR(T, c.device->CreateBuffer(&bd, nullptr, &buf));
  D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
  ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
  ud.Buffer.NumElements = 64;
  ud.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  Com<ID3D11UnorderedAccessView> rgba;
  CHECK_HR(T, c.device->CreateUnorderedAccessView(buf, &ud, &rgba));
  ud.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  Com<ID3D11UnorderedAccessView> bgra;
  HRESULT hr = c.device->CreateUnorderedAccessView(buf, &ud, &bgra);
  CHECK(T, hr == E_INVALIDARG && !bgra.p, emit("[INFO] bgra8 buffer uav: hr=0x%08x", (unsigned)hr));
}

static void
test_buffer_roundtrip(Ctx &c) {
  const char *T = "buffer_roundtrip";
  const UINT N = 65536;
  std::vector<uint8_t> pattern(N);
  for (UINT i = 0; i < N; i++)
    pattern[i] = (uint8_t)(i * 2654435761u >> 13);

  /* DEFAULT + UpdateSubresource */
  D3D11_BUFFER_DESC bd = {};
  bd.ByteWidth = N;
  bd.Usage = D3D11_USAGE_DEFAULT;
  bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  Com<ID3D11Buffer> buf;
  CHECK_HR(T, c.device->CreateBuffer(&bd, nullptr, &buf));
  c.ctx->UpdateSubresource(buf, 0, nullptr, pattern.data(), 0, 0);
  auto rb = readback_buffer(c, buf);
  CHECK(T, rb == pattern);

  /* IMMUTABLE with init data */
  bd.Usage = D3D11_USAGE_IMMUTABLE;
  D3D11_SUBRESOURCE_DATA init = {pattern.data(), 0, 0};
  Com<ID3D11Buffer> ibuf;
  CHECK_HR(T, c.device->CreateBuffer(&bd, &init, &ibuf));
  rb = readback_buffer(c, ibuf);
  CHECK(T, rb == pattern);

  /* DYNAMIC + Map(WRITE_DISCARD) */
  bd.Usage = D3D11_USAGE_DYNAMIC;
  bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  Com<ID3D11Buffer> dbuf;
  CHECK_HR(T, c.device->CreateBuffer(&bd, nullptr, &dbuf));
  D3D11_MAPPED_SUBRESOURCE map = {};
  CHECK_HR(T, c.ctx->Map(dbuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &map));
  memcpy(map.pData, pattern.data(), N);
  c.ctx->Unmap(dbuf, 0);
  rb = readback_buffer(c, dbuf);
  CHECK(T, rb == pattern);

  /* Partial CopySubresourceRegion buffer->buffer */
  Com<ID3D11Buffer> half;
  bd.Usage = D3D11_USAGE_DEFAULT;
  bd.CPUAccessFlags = 0;
  bd.ByteWidth = N / 2;
  CHECK_HR(T, c.device->CreateBuffer(&bd, nullptr, &half));
  D3D11_BOX box = {N / 4, 0, 0, N / 4 + N / 2, 1, 1};
  c.ctx->CopySubresourceRegion(half, 0, 0, 0, 0, buf, 0, &box);
  rb = readback_buffer(c, half);
  CHECK(T, rb.size() == N / 2 && memcmp(rb.data(), pattern.data() + N / 4, N / 2) == 0);
}

static void
test_texture_roundtrip(Ctx &c) {
  const char *T = "texture_roundtrip";
  const UINT W = 64, H = 64;
  std::vector<uint8_t> mip0(W * H * 4), mip1(W / 2 * H / 2 * 4);
  for (size_t i = 0; i < mip0.size(); i++)
    mip0[i] = (uint8_t)(i * 40503u >> 9);
  for (size_t i = 0; i < mip1.size(); i++)
    mip1[i] = (uint8_t)(i * 2246822519u >> 17);

  D3D11_TEXTURE2D_DESC td = {};
  td.Width = W;
  td.Height = H;
  td.MipLevels = 2;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc = {1, 0};
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  D3D11_SUBRESOURCE_DATA init[2] = {
      {mip0.data(), W * 4, 0},
      {mip1.data(), W / 2 * 4, 0},
  };
  Com<ID3D11Texture2D> tex;
  CHECK_HR(T, c.device->CreateTexture2D(&td, init, &tex));

  auto rb0 = readback_tex2d(c, tex, 0, 4);
  auto rb1 = readback_tex2d(c, tex, 1, 4);
  CHECK(T, rb0 == mip0);
  CHECK(T, rb1 == mip1);

  /* Partial CopySubresourceRegion into a second texture */
  td.MipLevels = 1;
  Com<ID3D11Texture2D> tex2;
  CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &tex2));
  D3D11_BOX box = {8, 8, 0, 40, 40, 1};
  c.ctx->CopySubresourceRegion(tex2, 0, 4, 4, 0, tex, 0, &box);
  auto rb2 = readback_tex2d(c, tex2, 0, 4);
  bool region_ok = true;
  for (UINT y = 0; y < 32 && region_ok; y++)
    region_ok = memcmp(&rb2[((y + 4) * W + 4) * 4], &mip0[((y + 8) * W + 8) * 4], 32 * 4) == 0;
  CHECK(T, region_ok);
}

/* Renders `verts` (triangle list) into a fresh RGBA8 RT of size WxH with the
 * given shaders bound; returns the readback. */
static std::vector<uint8_t>
draw_and_read(
    Ctx &c, UINT W, UINT H, const Vertex *verts, UINT nverts, const void *vs, size_t vs_len, const void *ps,
    size_t ps_len, DXGI_FORMAT rt_format = DXGI_FORMAT_R8G8B8A8_UNORM,
    void (*extra)(Ctx &, ID3D11DeviceContext *) = nullptr, ID3D11DeviceContext *record = nullptr, UINT instances = 0,
    UINT vb_slot = 0
) {
  ID3D11DeviceContext *ctx = record ? record : c.ctx.p;

  D3D11_TEXTURE2D_DESC td = {};
  td.Width = W;
  td.Height = H;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = rt_format;
  td.SampleDesc = {1, 0};
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET;
  Com<ID3D11Texture2D> rt;
  if (FAILED(c.device->CreateTexture2D(&td, nullptr, &rt)))
    return {};
  Com<ID3D11RenderTargetView> rtv;
  if (FAILED(c.device->CreateRenderTargetView(rt, nullptr, &rtv)))
    return {};

  D3D11_BUFFER_DESC bd = {};
  bd.ByteWidth = sizeof(Vertex) * nverts;
  bd.Usage = D3D11_USAGE_IMMUTABLE;
  bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
  D3D11_SUBRESOURCE_DATA init = {verts, 0, 0};
  Com<ID3D11Buffer> vb;
  if (FAILED(c.device->CreateBuffer(&bd, &init, &vb)))
    return {};

  Com<ID3D11VertexShader> vshader;
  Com<ID3D11PixelShader> pshader;
  Com<ID3D11InputLayout> layout;
  if (FAILED(c.device->CreateVertexShader(vs, vs_len, nullptr, &vshader)))
    return {};
  if (FAILED(c.device->CreatePixelShader(ps, ps_len, nullptr, &pshader)))
    return {};
  D3D11_INPUT_ELEMENT_DESC elems[3];
  memcpy(elems, kLayout, sizeof(elems));
  for (auto &e : elems)
    e.InputSlot = vb_slot;
  if (FAILED(c.device->CreateInputLayout(elems, 3, vs, vs_len, &layout)))
    return {};

  float clear[4] = {0, 0, 0, 1};
  ctx->ClearRenderTargetView(rtv, clear);
  ctx->OMSetRenderTargets(1, &rtv, nullptr);
  D3D11_VIEWPORT vp = {0, 0, (float)W, (float)H, 0, 1};
  ctx->RSSetViewports(1, &vp);
  UINT stride = sizeof(Vertex), offset = 0;
  ctx->IASetVertexBuffers(vb_slot, 1, &vb, &stride, &offset);
  ctx->IASetInputLayout(layout);
  ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  ctx->VSSetShader(vshader, nullptr, 0);
  ctx->PSSetShader(pshader, nullptr, 0);
  if (extra)
    extra(c, ctx);
  if (instances)
    ctx->DrawInstanced(nverts, instances, 0, 0);
  else
    ctx->Draw(nverts, 0);

  if (record) {
    Com<ID3D11CommandList> cl;
    if (FAILED(((ID3D11DeviceContext *)record)->FinishCommandList(FALSE, &cl)))
      return {};
    c.ctx->ExecuteCommandList(cl, FALSE);
  }
  auto out = readback_tex2d(c, rt, 0, 4);
  c.ctx->ClearState();
  return out;
}

/* Left half of the RT covered by a rectangle (two triangles), flat color.
 * Colors chosen exactly representable in UNORM8. */
static const Vertex kQuadLeft[6] = {
    {{-1, -1}, {0, 1}, {1, 0.5f, 0.25f, 1}}, {{-1, 1}, {0, 0}, {1, 0.5f, 0.25f, 1}},
    {{0, 1}, {0.5f, 0}, {1, 0.5f, 0.25f, 1}}, {{-1, -1}, {0, 1}, {1, 0.5f, 0.25f, 1}},
    {{0, 1}, {0.5f, 0}, {1, 0.5f, 0.25f, 1}}, {{0, -1}, {0.5f, 1}, {1, 0.5f, 0.25f, 1}},
};

static const Vertex kQuadFull[6] = {
    {{-1, -1}, {0, 1}, {1, 1, 1, 1}}, {{-1, 1}, {0, 0}, {1, 1, 1, 1}}, {{1, 1}, {1, 0}, {1, 1, 1, 1}},
    {{-1, -1}, {0, 1}, {1, 1, 1, 1}}, {{1, 1}, {1, 0}, {1, 1, 1, 1}},  {{1, -1}, {1, 1}, {1, 1, 1, 1}},
};

/* UpdateSubresource into STAGING resources (legal per MSDN: only IMMUTABLE and
 * DYNAMIC destinations are excluded): full and boxed writes to a buffer, an
 * RGBA8 2D texture (padded source pitch, a mip), a BC1 texture (block box) and
 * a 3D texture, each read back with Map(READ). */
static void
test_staging_update(Ctx &c) {
  const char *T = "staging_update";
  /* buffer */
  {
    const UINT N = 4096;
    std::vector<uint8_t> zero(N, 0), pat(N), pat2(200);
    for (UINT i = 0; i < N; i++) pat[i] = (uint8_t)(i * 7 + 1);
    for (UINT i = 0; i < 200; i++) pat2[i] = (uint8_t)(0xa0 ^ i);
    D3D11_BUFFER_DESC bd = {N, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE, 0, 0};
    D3D11_SUBRESOURCE_DATA init = {zero.data(), 0, 0};
    Com<ID3D11Buffer> sb;
    CHECK_HR(T, c.device->CreateBuffer(&bd, &init, &sb));
    c.ctx->UpdateSubresource(sb, 0, nullptr, pat.data(), 0, 0);
    D3D11_BOX box = {100, 0, 0, 300, 1, 1};
    c.ctx->UpdateSubresource(sb, 0, &box, pat2.data(), 0, 0);
    std::vector<uint8_t> want = pat;
    memcpy(want.data() + 100, pat2.data(), 200);
    /* A box reaching past the buffer is dropped, not written. */
    std::vector<uint8_t> big(N + 16, 0xee);
    D3D11_BOX past = {N - 16, 0, 0, 2 * N, 1, 1};
    c.ctx->UpdateSubresource(sb, 0, &past, big.data(), 0, 0);
    D3D11_MAPPED_SUBRESOURCE m = {};
    CHECK_HR(T, c.ctx->Map(sb, 0, D3D11_MAP_READ, 0, &m));
    CHECK(T, memcmp(m.pData, want.data(), N) == 0);
    c.ctx->Unmap(sb, 0);
  }
  /* BC1 blocks into a uint staging texture too small for them at that
   * origin: dropped, the staging texture untouched. */
  {
    D3D11_TEXTURE2D_DESC bd = {64, 64, 1, 1, DXGI_FORMAT_BC1_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                               D3D11_BIND_SHADER_RESOURCE, 0, 0};
    std::vector<uint8_t> blocks(16 * 16 * 8, 0x5a);
    D3D11_SUBRESOURCE_DATA binit = {blocks.data(), 16 * 8, 0};
    Com<ID3D11Texture2D> bc;
    CHECK_HR(T, c.device->CreateTexture2D(&bd, &binit, &bc));
    D3D11_TEXTURE2D_DESC sd = {4, 4, 1, 1, DXGI_FORMAT_R32G32_UINT, {1, 0}, D3D11_USAGE_STAGING, 0,
                               D3D11_CPU_ACCESS_READ, 0};
    std::vector<uint8_t> zeros(4 * 4 * 8, 0);
    D3D11_SUBRESOURCE_DATA sinit = {zeros.data(), 4 * 8, 0};
    Com<ID3D11Texture2D> st;
    CHECK_HR(T, c.device->CreateTexture2D(&sd, &sinit, &st));
    c.ctx->CopySubresourceRegion(st, 0, 2, 0, 0, bc, 0, nullptr);
    D3D11_MAPPED_SUBRESOURCE m = {};
    CHECK_HR(T, c.ctx->Map(st, 0, D3D11_MAP_READ, 0, &m));
    bool untouched = true;
    for (UINT y = 0; y < 4; y++)
      untouched = untouched && !memcmp((const uint8_t *)m.pData + y * m.RowPitch, zeros.data(), 4 * 8);
    CHECK(T, untouched);
    c.ctx->Unmap(st, 0);
  }
  /* RGBA8 2D, two mips */
  {
    const UINT W = 64, H = 32, SP = W * 4 + 16;
    D3D11_TEXTURE2D_DESC td = {W, H, 2, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_STAGING, 0,
                               D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE, 0};
    Com<ID3D11Texture2D> st;
    CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &st));
    std::vector<uint8_t> src(SP * H, 0xee);
    for (UINT y = 0; y < H; y++)
      for (UINT x = 0; x < W * 4; x++) src[y * SP + x] = (uint8_t)(x + y * 3);
    c.ctx->UpdateSubresource(st, 0, nullptr, src.data(), SP, 0);
    /* mip 1 (32x16): zero it, then write the box (8,4)-(24,12) */
    std::vector<uint8_t> z1(32 * 16 * 4, 0), b1(16 * 8 * 4);
    for (UINT i = 0; i < b1.size(); i++) b1[i] = (uint8_t)(0x55 + i);
    c.ctx->UpdateSubresource(st, 1, nullptr, z1.data(), 32 * 4, 0);
    D3D11_BOX box = {8, 4, 0, 24, 12, 1};
    c.ctx->UpdateSubresource(st, 1, &box, b1.data(), 16 * 4, 0);
    D3D11_MAPPED_SUBRESOURCE m = {};
    CHECK_HR(T, c.ctx->Map(st, 0, D3D11_MAP_READ, 0, &m));
    bool ok = true;
    for (UINT y = 0; y < H && ok; y++)
      ok = memcmp((const uint8_t *)m.pData + y * m.RowPitch, src.data() + y * SP, W * 4) == 0;
    CHECK(T, ok);
    c.ctx->Unmap(st, 0);
    CHECK_HR(T, c.ctx->Map(st, 1, D3D11_MAP_READ, 0, &m));
    ok = true;
    for (UINT y = 0; y < 16 && ok; y++)
      for (UINT x = 0; x < 32 && ok; x++) {
        const uint8_t *p = (const uint8_t *)m.pData + y * m.RowPitch + x * 4;
        bool in = x >= 8 && x < 24 && y >= 4 && y < 12;
        const uint8_t *e = in ? &b1[((y - 4) * 16 + (x - 8)) * 4] : &z1[0];
        ok = memcmp(p, e, 4) == 0;
      }
    CHECK(T, ok);
    c.ctx->Unmap(st, 1);
  }
  /* BC1 16x16: write the 2x2-block box at (4,4)-(12,12) */
  {
    D3D11_TEXTURE2D_DESC td = {16, 16, 1, 1, DXGI_FORMAT_BC1_UNORM, {1, 0}, D3D11_USAGE_STAGING, 0,
                               D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE, 0};
    Com<ID3D11Texture2D> st;
    CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &st));
    std::vector<uint8_t> z(4 * 8 * 4, 0), blk(2 * 8 * 2);
    for (UINT i = 0; i < blk.size(); i++) blk[i] = (uint8_t)(0x31 + i);
    c.ctx->UpdateSubresource(st, 0, nullptr, z.data(), 4 * 8, 0);
    D3D11_BOX box = {4, 4, 0, 12, 12, 1};
    c.ctx->UpdateSubresource(st, 0, &box, blk.data(), 2 * 8, 0);
    D3D11_MAPPED_SUBRESOURCE m = {};
    CHECK_HR(T, c.ctx->Map(st, 0, D3D11_MAP_READ, 0, &m));
    bool ok = true;
    for (UINT by = 0; by < 4 && ok; by++)
      for (UINT bx = 0; bx < 4 && ok; bx++) {
        const uint8_t *p = (const uint8_t *)m.pData + by * m.RowPitch + bx * 8;
        bool in = bx >= 1 && bx < 3 && by >= 1 && by < 3;
        ok = in ? memcmp(p, &blk[((by - 1) * 2 + (bx - 1)) * 8], 8) == 0 : memcmp(p, z.data(), 8) == 0;
      }
    CHECK(T, ok);
    c.ctx->Unmap(st, 0);
  }
  /* RGBA8 3D 4x4x3 with a depth pitch */
  {
    D3D11_TEXTURE3D_DESC td = {4, 4, 3, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_STAGING, 0,
                               D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE, 0};
    Com<ID3D11Texture3D> st;
    CHECK_HR(T, c.device->CreateTexture3D(&td, nullptr, &st));
    const UINT RP = 4 * 4, DP = RP * 4 + 32;
    std::vector<uint8_t> src(DP * 3, 0xcc);
    for (UINT z = 0; z < 3; z++)
      for (UINT i = 0; i < RP * 4; i++) src[z * DP + i] = (uint8_t)(z * 64 + i);
    c.ctx->UpdateSubresource(st, 0, nullptr, src.data(), RP, DP);
    D3D11_MAPPED_SUBRESOURCE m = {};
    CHECK_HR(T, c.ctx->Map(st, 0, D3D11_MAP_READ, 0, &m));
    bool ok = true;
    for (UINT z = 0; z < 3 && ok; z++)
      for (UINT y = 0; y < 4 && ok; y++)
        ok = memcmp((const uint8_t *)m.pData + z * m.DepthPitch + y * m.RowPitch, src.data() + z * DP + y * RP, RP) == 0;
    CHECK(T, ok);
    c.ctx->Unmap(st, 0);
  }
}

static void
test_draw_basic(Ctx &c) {
  const char *T = "draw_basic";
  const UINT W = 128, H = 128;
  auto img =
      draw_and_read(c, W, H, kQuadLeft, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_color, sizeof(dxbc_ps_color));
  CHECK(T, img.size() == W * H * 4, return);
  /* 0.5 -> 127.5: allow the half-ULP rounding either way; 0.25 -> 63.75 */
  CHECK(T, px_eq(img, W, 16, 64, 255, 128, 64, 255, 1), log_px(img, W, 16, 64, "left"));
  CHECK(T, px_eq(img, W, 100, 64, 0, 0, 0, 255, 0), log_px(img, W, 100, 64, "right"));
  emit("[CRC] %s.rt = 0x%08x", T, crc32_of(img.data(), img.size()));
}

/* D3D11 has 32 input slots (D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT); the
 * same quad drawn from the last one must match slot 0, and the binding must
 * read back through IAGetVertexBuffers and go away with ClearState. */
static Com<ID3D11Buffer> g_hi_vb;
static UINT g_hi_stride, g_hi_offset;

static void
grab_last_vertex_slot(Ctx &, ID3D11DeviceContext *ctx) {
  ctx->IAGetVertexBuffers(31, 1, &g_hi_vb, &g_hi_stride, &g_hi_offset);
}

static void
test_draw_last_vertex_slot(Ctx &c) {
  const char *T = "draw_last_vertex_slot";
  const UINT W = 128, H = 128;
  auto ref =
      draw_and_read(c, W, H, kQuadLeft, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_color, sizeof(dxbc_ps_color));
  auto img = draw_and_read(
      c, W, H, kQuadLeft, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_color, sizeof(dxbc_ps_color),
      DXGI_FORMAT_R8G8B8A8_UNORM, grab_last_vertex_slot, nullptr, 0, 31
  );
  CHECK(T, img.size() == W * H * 4, return);
  CHECK(T, img == ref);
  CHECK(T, g_hi_vb && g_hi_stride == sizeof(Vertex) && g_hi_offset == 0);
  if (g_hi_vb) {
    g_hi_vb->Release();
    g_hi_vb.p = nullptr;
  }
  /* draw_and_read ends with ClearState */
  ID3D11Buffer *after = nullptr;
  UINT stride = 1, offset = 1;
  c.ctx->IAGetVertexBuffers(31, 1, &after, &stride, &offset);
  CHECK(T, after == nullptr && stride == 0 && offset == 0);
  if (after)
    after->Release();
}

/* ps_compat carries the DXBC patterns whose AIR translation used to emit
 * constructs pre-LLVM-8-era bitcode readers reject (fneg/UNOP, funnel-shift
 * intrinsics): on an affected OS (e.g. iOS 16.3) the un-lowered forms fail
 * pipeline creation with AGX "Failed to materializeAll", and the lowered
 * replacements must still compute the same pixels. */
static void
test_compat_shapes(Ctx &c) {
  const char *T = "compat_shapes";
  const UINT W = 64, H = 64;
  auto img = draw_and_read(
      c, W, H, kQuadFull, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_compat, sizeof(dxbc_ps_compat));
  CHECK(T, img.size() == W * H * 4, return);
  /* color=(1,1,1,1): r = saturate(-(1*1)) + 0.5 = 0.5 (half-ULP window),
   * g = ((200<<3)|(200>>29)) & 255 = 64, b = max(100, 55) = 100 */
  CHECK(T, px_eq(img, W, 32, 32, 128, 64, 100, 255, 1), log_px(img, W, 32, 32, "center"));
  emit("[CRC] %s.rt = 0x%08x", T, crc32_of(img.data(), img.size()));
}

static void
test_draw_deferred(Ctx &c) {
  const char *T = "draw_deferred";
  const UINT W = 128, H = 128;
  auto ref =
      draw_and_read(c, W, H, kQuadLeft, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_color, sizeof(dxbc_ps_color));
  Com<ID3D11DeviceContext> def;
  CHECK_HR(T, c.device->CreateDeferredContext(0, &def));
  auto img = draw_and_read(
      c, W, H, kQuadLeft, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_color, sizeof(dxbc_ps_color),
      DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, def.p
  );
  CHECK(T, !img.empty() && img == ref);
}

static Com<ID3D11Buffer> g_cbuf; /* bound by the cbuf extra */

static void
extra_bind_cbuf(Ctx &c, ID3D11DeviceContext *ctx) {
  ctx->PSSetConstantBuffers(0, 1, &g_cbuf);
}

static void
test_draw_cbuffer(Ctx &c) {
  const char *T = "draw_cbuffer";
  const UINT W = 64, H = 64;
  float color[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  D3D11_BUFFER_DESC bd = {};
  bd.ByteWidth = sizeof(color);
  bd.Usage = D3D11_USAGE_DEFAULT;
  bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  D3D11_SUBRESOURCE_DATA init = {color, 0, 0};
  CHECK_HR(T, c.device->CreateBuffer(&bd, &init, &g_cbuf));
  auto img = draw_and_read(
      c, W, H, kQuadFull, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_cbuf, sizeof(dxbc_ps_cbuf),
      DXGI_FORMAT_R8G8B8A8_UNORM, extra_bind_cbuf
  );
  CHECK(T, img.size() == W * H * 4, return);
  CHECK(T, px_eq(img, W, 32, 32, 64, 128, 191, 255, 1), log_px(img, W, 32, 32, "center"));
  emit("[CRC] %s.rt = 0x%08x", T, crc32_of(img.data(), img.size()));
  g_cbuf.p->Release();
  g_cbuf.p = nullptr;
}

static Com<ID3D11ShaderResourceView> g_srv;
static Com<ID3D11SamplerState> g_sampler;

static void
extra_bind_tex(Ctx &c, ID3D11DeviceContext *ctx) {
  ctx->PSSetShaderResources(0, 1, &g_srv);
  ctx->PSSetSamplers(0, 1, &g_sampler);
}

static void
test_draw_textured(Ctx &c) {
  const char *T = "draw_textured";
  const UINT W = 64, H = 64;
  /* 2x2 texture, one solid color per quadrant */
  const uint8_t texels[16] = {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 0, 255};
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = 2;
  td.Height = 2;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc = {1, 0};
  td.Usage = D3D11_USAGE_IMMUTABLE;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  D3D11_SUBRESOURCE_DATA init = {texels, 8, 0};
  Com<ID3D11Texture2D> tex;
  CHECK_HR(T, c.device->CreateTexture2D(&td, &init, &tex));
  CHECK_HR(T, c.device->CreateShaderResourceView(tex, nullptr, &g_srv));
  D3D11_SAMPLER_DESC sd = {};
  sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
  sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  CHECK_HR(T, c.device->CreateSamplerState(&sd, &g_sampler));

  auto img = draw_and_read(
      c, W, H, kQuadFull, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_tex, sizeof(dxbc_ps_tex),
      DXGI_FORMAT_R8G8B8A8_UNORM, extra_bind_tex
  );
  CHECK(T, img.size() == W * H * 4, return);
  CHECK(T, px_eq(img, W, 16, 16, 255, 0, 0, 255, 0), log_px(img, W, 16, 16, "tl"));
  CHECK(T, px_eq(img, W, 48, 16, 0, 255, 0, 255, 0), log_px(img, W, 48, 16, "tr"));
  CHECK(T, px_eq(img, W, 16, 48, 0, 0, 255, 255, 0), log_px(img, W, 16, 48, "bl"));
  CHECK(T, px_eq(img, W, 48, 48, 255, 255, 0, 255, 0), log_px(img, W, 48, 48, "br"));
  emit("[CRC] %s.rt = 0x%08x", T, crc32_of(img.data(), img.size()));
  g_srv.p->Release();
  g_srv.p = nullptr;
  g_sampler.p->Release();
  g_sampler.p = nullptr;
}

static void
test_draw_instanced(Ctx &c) {
  const char *T = "draw_instanced";
  const UINT W = 128, H = 64;
  /* A narrow quad on the left; instance 1 lands 0.5 NDC (32px) to the right
   * at half intensity (color * 1/2). */
  Vertex verts[6];
  memcpy(verts, kQuadLeft, sizeof(verts));
  for (auto &v : verts) {
    v.pos[0] = v.pos[0] < 0 ? -1.f : -0.5f;
    v.color[0] = 1;
    v.color[1] = 1;
    v.color[2] = 1;
  }
  auto img = draw_and_read(
      c, W, H, verts, 6, dxbc_vs_inst, sizeof(dxbc_vs_inst), dxbc_ps_color, sizeof(dxbc_ps_color),
      DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, nullptr, 2
  );
  CHECK(T, img.size() == W * H * 4, return);
  CHECK(T, px_eq(img, W, 8, 32, 255, 255, 255, 255, 0), log_px(img, W, 8, 32, "inst0"));
  CHECK(T, px_eq(img, W, 40, 32, 128, 128, 128, 128, 1), log_px(img, W, 40, 32, "inst1"));
  CHECK(T, px_eq(img, W, 80, 32, 0, 0, 0, 255, 0), log_px(img, W, 80, 32, "bg"));
  emit("[CRC] %s.rt = 0x%08x", T, crc32_of(img.data(), img.size()));
}

static void
test_depth(Ctx &c) {
  const char *T = "depth";
  const UINT W = 64, H = 64;

  D3D11_TEXTURE2D_DESC td = {};
  td.Width = W;
  td.Height = H;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc = {1, 0};
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET;
  Com<ID3D11Texture2D> rt;
  CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &rt));
  Com<ID3D11RenderTargetView> rtv;
  CHECK_HR(T, c.device->CreateRenderTargetView(rt, nullptr, &rtv));

  td.Format = DXGI_FORMAT_D32_FLOAT;
  td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
  Com<ID3D11Texture2D> ds;
  CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &ds));
  Com<ID3D11DepthStencilView> dsv;
  CHECK_HR(T, c.device->CreateDepthStencilView(ds, nullptr, &dsv));

  /* Full-screen green at z=0.25 (uv.x carries z for vs_depth), then
   * full-screen red at z=0.75: depth LESS keeps green. */
  Vertex green[6], red[6];
  memcpy(green, kQuadFull, sizeof(green));
  memcpy(red, kQuadFull, sizeof(red));
  for (auto &v : green) {
    v.uv[0] = 0.25f;
    v.color[0] = 0;
    v.color[1] = 1;
    v.color[2] = 0;
  }
  for (auto &v : red) {
    v.uv[0] = 0.75f;
    v.color[0] = 1;
    v.color[1] = 0;
    v.color[2] = 0;
  }
  Vertex all[12];
  memcpy(all, green, sizeof(green));
  memcpy(all + 6, red, sizeof(red));

  D3D11_BUFFER_DESC bd = {};
  bd.ByteWidth = sizeof(all);
  bd.Usage = D3D11_USAGE_IMMUTABLE;
  bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
  D3D11_SUBRESOURCE_DATA init = {all, 0, 0};
  Com<ID3D11Buffer> vb;
  CHECK_HR(T, c.device->CreateBuffer(&bd, &init, &vb));

  Com<ID3D11VertexShader> vshader;
  Com<ID3D11PixelShader> pshader;
  Com<ID3D11InputLayout> layout;
  CHECK_HR(T, c.device->CreateVertexShader(dxbc_vs_depth, sizeof(dxbc_vs_depth), nullptr, &vshader));
  CHECK_HR(T, c.device->CreatePixelShader(dxbc_ps_color, sizeof(dxbc_ps_color), nullptr, &pshader));
  CHECK_HR(T, c.device->CreateInputLayout(kLayout, 3, dxbc_vs_depth, sizeof(dxbc_vs_depth), &layout));

  D3D11_DEPTH_STENCIL_DESC dsd = {};
  dsd.DepthEnable = TRUE;
  dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
  dsd.DepthFunc = D3D11_COMPARISON_LESS;
  Com<ID3D11DepthStencilState> dss;
  CHECK_HR(T, c.device->CreateDepthStencilState(&dsd, &dss));

  float clear[4] = {0, 0, 0, 1};
  c.ctx->ClearRenderTargetView(rtv, clear);
  c.ctx->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
  c.ctx->OMSetRenderTargets(1, &rtv, dsv);
  c.ctx->OMSetDepthStencilState(dss, 0);
  D3D11_VIEWPORT vp = {0, 0, (float)W, (float)H, 0, 1};
  c.ctx->RSSetViewports(1, &vp);
  UINT stride = sizeof(Vertex), offset = 0;
  c.ctx->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
  c.ctx->IASetInputLayout(layout);
  c.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  c.ctx->VSSetShader(vshader, nullptr, 0);
  c.ctx->PSSetShader(pshader, nullptr, 0);
  c.ctx->Draw(12, 0);
  auto img = readback_tex2d(c, rt, 0, 4);
  c.ctx->ClearState();
  CHECK(T, img.size() == W * H * 4, return);
  CHECK(T, px_eq(img, W, 32, 32, 0, 255, 0, 255, 0), log_px(img, W, 32, 32, "center"));
  emit("[CRC] %s.rt = 0x%08x", T, crc32_of(img.data(), img.size()));
}

static Com<ID3D11BlendState> g_blend;

static void
extra_bind_blend(Ctx &c, ID3D11DeviceContext *ctx) {
  float bf[4] = {0, 0, 0, 0};
  ctx->OMSetBlendState(g_blend, bf, 0xFFFFFFFF);
}

static void
test_blend_additive(Ctx &c) {
  const char *T = "blend_additive";
  const UINT W = 64, H = 64;
  D3D11_BLEND_DESC bd = {};
  bd.RenderTarget[0].BlendEnable = TRUE;
  bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
  bd.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
  bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
  bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
  bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
  bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
  bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  CHECK_HR(T, c.device->CreateBlendState(&bd, &g_blend));

  /* Draw the quarter-intensity full quad twice in one Draw call (12 verts):
   * 0.25 + 0.25 = 0.5 over black clear + 1 alpha saturates alpha. */
  Vertex quad[12];
  memcpy(quad, kQuadFull, sizeof(kQuadFull));
  memcpy(quad + 6, kQuadFull, sizeof(kQuadFull));
  for (auto &v : quad) {
    v.color[0] = 0.25f;
    v.color[1] = 0.25f;
    v.color[2] = 0.25f;
    v.color[3] = 0.25f;
  }
  auto img = draw_and_read(
      c, W, H, quad, 12, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_color, sizeof(dxbc_ps_color),
      DXGI_FORMAT_R8G8B8A8_UNORM, extra_bind_blend
  );
  CHECK(T, img.size() == W * H * 4, return);
  CHECK(T, px_eq(img, W, 32, 32, 128, 128, 128, 255, 1), log_px(img, W, 32, 32, "center"));
  emit("[CRC] %s.rt = 0x%08x", T, crc32_of(img.data(), img.size()));
  g_blend.p->Release();
  g_blend.p = nullptr;
}

static void
test_msaa_resolve(Ctx &c) {
  const char *T = "msaa_resolve";
  const UINT W = 64, H = 64;
  UINT quality = 0;
  HRESULT hr = c.device->CheckMultisampleQualityLevels(DXGI_FORMAT_R8G8B8A8_UNORM, 4, &quality);
  emit("[INFO] msaa4 quality levels = %u (hr=0x%08x)", quality, (unsigned)hr);
  if (FAILED(hr) || quality == 0) {
    emit("[INFO] %s: 4x MSAA unsupported, skipping", T);
    return;
  }
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = W;
  td.Height = H;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc = {4, 0};
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET;
  Com<ID3D11Texture2D> ms;
  CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &ms));
  Com<ID3D11RenderTargetView> rtv;
  CHECK_HR(T, c.device->CreateRenderTargetView(ms, nullptr, &rtv));
  td.SampleDesc = {1, 0};
  td.BindFlags = 0;
  Com<ID3D11Texture2D> resolved;
  CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &resolved));

  D3D11_BUFFER_DESC bdv = {};
  bdv.ByteWidth = sizeof(kQuadLeft);
  bdv.Usage = D3D11_USAGE_IMMUTABLE;
  bdv.BindFlags = D3D11_BIND_VERTEX_BUFFER;
  D3D11_SUBRESOURCE_DATA init = {kQuadLeft, 0, 0};
  Com<ID3D11Buffer> vb;
  CHECK_HR(T, c.device->CreateBuffer(&bdv, &init, &vb));
  Com<ID3D11VertexShader> vshader;
  Com<ID3D11PixelShader> pshader;
  Com<ID3D11InputLayout> layout;
  CHECK_HR(T, c.device->CreateVertexShader(dxbc_vs_pass, sizeof(dxbc_vs_pass), nullptr, &vshader));
  CHECK_HR(T, c.device->CreatePixelShader(dxbc_ps_color, sizeof(dxbc_ps_color), nullptr, &pshader));
  CHECK_HR(T, c.device->CreateInputLayout(kLayout, 3, dxbc_vs_pass, sizeof(dxbc_vs_pass), &layout));

  float clear[4] = {0, 0, 0, 1};
  c.ctx->ClearRenderTargetView(rtv, clear);
  c.ctx->OMSetRenderTargets(1, &rtv, nullptr);
  D3D11_VIEWPORT vp = {0, 0, (float)W, (float)H, 0, 1};
  c.ctx->RSSetViewports(1, &vp);
  UINT stride = sizeof(Vertex), offset = 0;
  c.ctx->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
  c.ctx->IASetInputLayout(layout);
  c.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  c.ctx->VSSetShader(vshader, nullptr, 0);
  c.ctx->PSSetShader(pshader, nullptr, 0);
  c.ctx->Draw(6, 0);
  c.ctx->ResolveSubresource(resolved, 0, ms, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
  auto img = readback_tex2d(c, resolved, 0, 4);
  c.ctx->ClearState();
  CHECK(T, img.size() == W * H * 4, return);
  /* interior pixels are fully covered -> exact */
  CHECK(T, px_eq(img, W, 8, 32, 255, 128, 64, 255, 1), log_px(img, W, 8, 32, "interior"));
  CHECK(T, px_eq(img, W, 56, 32, 0, 0, 0, 255, 0), log_px(img, W, 56, 32, "outside"));
  emit("[CRC] %s.rt = 0x%08x", T, crc32_of(img.data(), img.size()));
}

static void
test_compute(Ctx &c) {
  const char *T = "compute";
  const UINT N = 256;
  std::vector<uint32_t> input(N);
  for (UINT i = 0; i < N; i++)
    input[i] = i * 7 + 3;

  D3D11_BUFFER_DESC bd = {};
  bd.ByteWidth = N * 4;
  bd.Usage = D3D11_USAGE_IMMUTABLE;
  bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
  bd.StructureByteStride = 4;
  D3D11_SUBRESOURCE_DATA init = {input.data(), 0, 0};
  Com<ID3D11Buffer> inbuf;
  CHECK_HR(T, c.device->CreateBuffer(&bd, &init, &inbuf));
  Com<ID3D11ShaderResourceView> srv;
  CHECK_HR(T, c.device->CreateShaderResourceView(inbuf, nullptr, &srv));

  bd.Usage = D3D11_USAGE_DEFAULT;
  bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
  Com<ID3D11Buffer> outbuf;
  CHECK_HR(T, c.device->CreateBuffer(&bd, nullptr, &outbuf));
  Com<ID3D11UnorderedAccessView> uav;
  CHECK_HR(T, c.device->CreateUnorderedAccessView(outbuf, nullptr, &uav));

  bd.ByteWidth = 4;
  bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
  bd.StructureByteStride = 0;
  uint32_t zero = 0;
  D3D11_SUBRESOURCE_DATA zinit = {&zero, 0, 0};
  Com<ID3D11Buffer> counter;
  CHECK_HR(T, c.device->CreateBuffer(&bd, &zinit, &counter));
  D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
  ud.Format = DXGI_FORMAT_R32_TYPELESS;
  ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
  ud.Buffer.NumElements = 1;
  ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
  Com<ID3D11UnorderedAccessView> counter_uav;
  CHECK_HR(T, c.device->CreateUnorderedAccessView(counter, &ud, &counter_uav));

  Com<ID3D11ComputeShader> cs;
  CHECK_HR(T, c.device->CreateComputeShader(dxbc_cs_main, sizeof(dxbc_cs_main), nullptr, &cs));

  c.ctx->CSSetShader(cs, nullptr, 0);
  c.ctx->CSSetShaderResources(0, 1, &srv);
  ID3D11UnorderedAccessView *uavs[2] = {uav, counter_uav};
  c.ctx->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
  c.ctx->Dispatch(N / 64, 1, 1);
  c.ctx->ClearState();

  auto rb = readback_buffer(c, outbuf);
  CHECK(T, rb.size() == N * 4, return);
  bool values_ok = true;
  const uint32_t *words = (const uint32_t *)rb.data();
  for (UINT i = 0; i < N && values_ok; i++)
    values_ok = words[i] == input[i] * 3 + i;
  CHECK(T, values_ok);

  auto rc = readback_buffer(c, counter);
  CHECK(T, rc.size() == 4, return);
  uint32_t sum = *(const uint32_t *)rc.data();
  CHECK(T, sum == N * (N - 1) / 2, emit("[INFO]   counter = %u expected %u", sum, N * (N - 1) / 2));
}

/* A typed buffer SRV of B8G8R8A8_UNORM on a DEFAULT buffer the GPU may
 * write, read by a compute shader.  Metal reads BGRA8Unorm as a texture
 * buffer but cannot write it as one, and refuses a texture buffer of it
 * made with shader-write usage; the view is made read-only.  The shader
 * reads each texel's channels in RGBA order. */
static void
test_typed_buffer_srv_bgra8(Ctx &c) {
  const char *T = "typed_buffer_srv_bgra8";
  const UINT N = 64;
  std::vector<uint32_t> texels(N);
  for (UINT i = 0; i < N; i++) /* bytes B, G, R, A */
    texels[i] = i | ((255u - i) << 8) | (0x80u << 16) | (0xffu << 24);

  D3D11_BUFFER_DESC bd = {};
  bd.ByteWidth = N * 4;
  bd.Usage = D3D11_USAGE_DEFAULT;
  bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
  D3D11_SUBRESOURCE_DATA init = {texels.data(), 0, 0};
  Com<ID3D11Buffer> inbuf;
  CHECK_HR(T, c.device->CreateBuffer(&bd, &init, &inbuf));
  D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
  sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
  sd.Buffer.NumElements = N;
  Com<ID3D11ShaderResourceView> srv;
  CHECK_HR(T, c.device->CreateShaderResourceView(inbuf, &sd, &srv));

  bd.ByteWidth = N * 16;
  bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
  bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
  bd.StructureByteStride = 16;
  Com<ID3D11Buffer> outbuf;
  CHECK_HR(T, c.device->CreateBuffer(&bd, nullptr, &outbuf));
  Com<ID3D11UnorderedAccessView> uav;
  CHECK_HR(T, c.device->CreateUnorderedAccessView(outbuf, nullptr, &uav));

  Com<ID3D11ComputeShader> cs;
  CHECK_HR(T, c.device->CreateComputeShader(dxbc_cs_typed, sizeof(dxbc_cs_typed), nullptr, &cs));
  c.ctx->CSSetShader(cs, nullptr, 0);
  c.ctx->CSSetShaderResources(0, 1, &srv);
  c.ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
  c.ctx->Dispatch(N / 64, 1, 1);
  c.ctx->ClearState();

  auto rb = readback_buffer(c, outbuf);
  CHECK(T, rb.size() == N * 16, return);
  const float *out = (const float *)rb.data();
  bool ok = true;
  for (UINT i = 0; i < N && ok; i++) {
    const float want[4] = {0x80 / 255.0f, (255u - i) / 255.0f, i / 255.0f, 1.0f};
    for (unsigned k = 0; k < 4; k++)
      ok = ok && std::fabs(out[i * 4 + k] - want[k]) < 1e-6f;
    if (!ok)
      emit("[INFO]   texel %u = (%f, %f, %f, %f)", i, out[i * 4], out[i * 4 + 1], out[i * 4 + 2],
           out[i * 4 + 3]);
  }
  CHECK(T, ok);
}

static void
test_query_event(Ctx &c) {
  const char *T = "query_event";
  D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
  Com<ID3D11Query> q;
  CHECK_HR(T, c.device->CreateQuery(&qd, &q));
  c.ctx->End(q);
  c.ctx->Flush();
  BOOL done = FALSE;
  HRESULT hr = S_FALSE;
  for (int i = 0; i < 10000 && hr == S_FALSE; i++)
    hr = c.ctx->GetData(q, &done, sizeof(done), 0);
  CHECK(T, hr == S_OK && done == TRUE);

  /* Occlusion query around a covered draw.  The draw is inlined: a
   * synchronizing Map between Begin and End would split the command buffer
   * while the visibility counter is live. */
  qd.Query = D3D11_QUERY_OCCLUSION;
  Com<ID3D11Query> oq;
  CHECK_HR(T, c.device->CreateQuery(&qd, &oq));

  const UINT W = 32, H = 32;
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = W;
  td.Height = H;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc = {1, 0};
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET;
  Com<ID3D11Texture2D> rt;
  CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &rt));
  Com<ID3D11RenderTargetView> rtv;
  CHECK_HR(T, c.device->CreateRenderTargetView(rt, nullptr, &rtv));
  D3D11_BUFFER_DESC bd = {};
  bd.ByteWidth = sizeof(kQuadLeft);
  bd.Usage = D3D11_USAGE_IMMUTABLE;
  bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
  D3D11_SUBRESOURCE_DATA init = {kQuadLeft, 0, 0};
  Com<ID3D11Buffer> vb;
  CHECK_HR(T, c.device->CreateBuffer(&bd, &init, &vb));
  Com<ID3D11VertexShader> vshader;
  Com<ID3D11PixelShader> pshader;
  Com<ID3D11InputLayout> layout;
  CHECK_HR(T, c.device->CreateVertexShader(dxbc_vs_pass, sizeof(dxbc_vs_pass), nullptr, &vshader));
  CHECK_HR(T, c.device->CreatePixelShader(dxbc_ps_color, sizeof(dxbc_ps_color), nullptr, &pshader));
  CHECK_HR(T, c.device->CreateInputLayout(kLayout, 3, dxbc_vs_pass, sizeof(dxbc_vs_pass), &layout));

  float clear[4] = {0, 0, 0, 1};
  c.ctx->ClearRenderTargetView(rtv, clear);
  c.ctx->OMSetRenderTargets(1, &rtv, nullptr);
  D3D11_VIEWPORT vp = {0, 0, (float)W, (float)H, 0, 1};
  c.ctx->RSSetViewports(1, &vp);
  UINT stride = sizeof(Vertex), offset = 0;
  c.ctx->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
  c.ctx->IASetInputLayout(layout);
  c.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  c.ctx->VSSetShader(vshader, nullptr, 0);
  c.ctx->PSSetShader(pshader, nullptr, 0);
  c.ctx->Begin(oq);
  c.ctx->Draw(6, 0);
  c.ctx->End(oq);
  c.ctx->Flush();
  UINT64 samples = 0;
  hr = S_FALSE;
  for (int i = 0; i < 5000 && hr == S_FALSE; i++) {
    hr = c.ctx->GetData(oq, &samples, sizeof(samples), 0);
    if (hr == S_FALSE)
      usleep(1000);
  }
  c.ctx->ClearState();
  emit("[INFO] occlusion samples = %llu (hr=0x%08x)", (unsigned long long)samples, (unsigned)hr);
  CHECK(T, hr == S_OK && samples == (W / 2) * H); /* left half covered */
}

static void
test_fence_event(Ctx &c) {
  const char *T = "fence_event";
  Com<ID3D11Device5> dev5;
  if (FAILED(c.device->QueryInterface(__uuidof(ID3D11Device5), (void **)&dev5))) {
    emit("[INFO] %s: ID3D11Device5 unsupported, skipping", T);
    return;
  }
  Com<ID3D11DeviceContext4> ctx4;
  CHECK_HR(T, c.ctx->QueryInterface(__uuidof(ID3D11DeviceContext4), (void **)&ctx4));
  Com<ID3D11Fence> fence;
  CHECK_HR(T, dev5->CreateFence(0, D3D11_FENCE_FLAG_NONE, __uuidof(ID3D11Fence), (void **)&fence));

  void *event = dxmt_event_create(0, 0);
  CHECK(T, event != nullptr, return);
  CHECK_HR(T, fence->SetEventOnCompletion(1, (HANDLE)event));
  CHECK_HR(T, ctx4->Signal(fence, 1));
  c.ctx->Flush();
  int wait = dxmt_event_wait(event, 5ull * 1000 * 1000 * 1000);
  CHECK(T, wait == 0 /* DXMT_WAIT_SIGNALED */, emit("[INFO]   wait = %d", wait));
  CHECK(T, fence->GetCompletedValue() >= 1);
  dxmt_event_close(event);
}

static int
count_open_fds() {
  int n = 0;
  for (int fd = 0, max = getdtablesize(); fd < max; fd++)
    if (fcntl(fd, F_GETFD) != -1)
      n++;
  return n;
}

/* An embedder's waits on values a fence never reaches (each event polled
 * through a dup_fd and closed when the wait is abandoned) hold their events
 * only while the fence lives: releasing it gives their fds back.  A value the
 * GPU work queued before the release reaches still sets its event. */
static void
test_fence_event_release(Ctx &c) {
  const char *T = "fence_event_release";
  Com<ID3D11Device5> dev5;
  if (FAILED(c.device->QueryInterface(__uuidof(ID3D11Device5), (void **)&dev5))) {
    emit("[INFO] %s: ID3D11Device5 unsupported, skipping", T);
    return;
  }
  Com<ID3D11DeviceContext4> ctx4;
  CHECK_HR(T, c.ctx->QueryInterface(__uuidof(ID3D11DeviceContext4), (void **)&ctx4));
  const int N = 32;
  const int before = count_open_fds();
  ID3D11Fence *fence = nullptr;
  CHECK_HR(T, dev5->CreateFence(0, D3D11_FENCE_FLAG_NONE, __uuidof(ID3D11Fence), (void **)&fence));
  int registered = 0;
  for (int i = 0; i < N; i++) {
    void *event = dxmt_event_create(0, 0);
    if (!event)
      break;
    if (SUCCEEDED(fence->SetEventOnCompletion(1ull << 40, (HANDLE)event)))
      registered++;
    int fd = dxmt_event_dup_fd(event);
    if (fd >= 0)
      close(fd);
    dxmt_event_close(event);
  }
  CHECK(T, registered == N, emit("[INFO]   registered = %d", registered));
  void *reached = dxmt_event_create(0, 0);
  CHECK(T, reached != nullptr, fence->Release(); return);
  CHECK_HR(T, fence->SetEventOnCompletion(1, (HANDLE)reached));
  CHECK_HR(T, ctx4->Signal(fence, 1));
  const int held = count_open_fds();
  fence->Release();
  int wait = dxmt_event_wait(reached, 5ull * 1000 * 1000 * 1000);
  CHECK(T, wait == 0 /* DXN_WAIT_SIGNALED */, emit("[INFO]   wait = %d", wait));
  dxmt_event_close(reached);
  int after = count_open_fds();
  for (int i = 0; i < 2000 && after > before; i++) {
    usleep(1000);
    after = count_open_fds();
  }
  emit("[INFO] %s: open fds before %d, with %d waits pending %d, after the release %d", T, before, N, held, after);
  CHECK(T, held - before >= N);
  CHECK(T, after <= before);
}

/* A context Wait on a fence nothing on the GPU signals holds the work behind
 * it; dxmt_d3d11_fence_signal raises the fence from the CPU and lets it go,
 * and never lowers it. */
static uint32_t
fence_hold_pixel(Ctx &c, ID3D11Texture2D *staging) {
  D3D11_MAPPED_SUBRESOURCE m;
  if (FAILED(c.ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m)))
    return 0xdeadbeef;
  const uint32_t px = ((const uint32_t *)m.pData)[0];
  c.ctx->Unmap(staging, 0);
  return px;
}

static bool
fence_reached(ID3D11Fence *f, uint64_t v, unsigned ms) {
  for (unsigned i = 0; i < ms; i++) {
    if (f->GetCompletedValue() >= v)
      return true;
    usleep(1000);
  }
  return f->GetCompletedValue() >= v;
}

static void
test_fence_cpu_signal(Ctx &c) {
  const char *T = "fence_cpu_signal";
  Com<ID3D11Device5> dev5;
  if (FAILED(c.device->QueryInterface(__uuidof(ID3D11Device5), (void **)&dev5))) {
    emit("[INFO] %s: ID3D11Device5 unsupported, skipping", T);
    return;
  }
  Com<ID3D11DeviceContext4> ctx4;
  CHECK_HR(T, c.ctx->QueryInterface(__uuidof(ID3D11DeviceContext4), (void **)&ctx4));
  Com<ID3D11Fence> order, done;
  CHECK_HR(T, dev5->CreateFence(0, D3D11_FENCE_FLAG_NONE, __uuidof(ID3D11Fence), (void **)&order));
  CHECK_HR(T, dev5->CreateFence(0, D3D11_FENCE_FLAG_NONE, __uuidof(ID3D11Fence), (void **)&done));

  D3D11_TEXTURE2D_DESC td = {};
  td.Width = td.Height = 4;
  td.MipLevels = td.ArraySize = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET;
  Com<ID3D11Texture2D> rt, staging;
  CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &rt));
  td.Usage = D3D11_USAGE_STAGING;
  td.BindFlags = 0;
  td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &staging));
  Com<ID3D11RenderTargetView> rtv;
  CHECK_HR(T, c.device->CreateRenderTargetView(rt.p, nullptr, &rtv));

  const float red[4] = {1, 0, 0, 1}, green[4] = {0, 1, 0, 1};
  c.ctx->ClearRenderTargetView(rtv.p, red);
  c.ctx->CopyResource(staging.p, rt.p);
  CHECK(T, fence_hold_pixel(c, staging.p) == 0xff0000ffu);

  /* Held: nothing raises the fence for 300 ms. */
  CHECK_HR(T, ctx4->Wait(order.p, 1));
  c.ctx->ClearRenderTargetView(rtv.p, green);
  c.ctx->CopyResource(staging.p, rt.p);
  CHECK_HR(T, ctx4->Signal(done.p, 1));
  c.ctx->Flush();
  CHECK(T, !fence_reached(done.p, 1, 300));
  CHECK(T, order->GetCompletedValue() == 0);

  /* Released by the CPU raise, in order. */
  CHECK(T, dxmt_d3d11_fence_signal(order.p, 1) == S_OK);
  CHECK(T, fence_reached(done.p, 1, 5000));
  CHECK(T, order->GetCompletedValue() == 1);
  CHECK(T, fence_hold_pixel(c, staging.p) == 0xff00ff00u);

  /* Never lowered; a value already reached changes nothing. */
  CHECK(T, dxmt_d3d11_fence_signal(order.p, 5) == S_OK);
  CHECK(T, dxmt_d3d11_fence_signal(order.p, 3) == S_OK);
  CHECK(T, order->GetCompletedValue() == 5);

  /* A raise ahead of the Wait lets it through at once. */
  CHECK_HR(T, ctx4->Wait(order.p, 5));
  CHECK_HR(T, ctx4->Signal(done.p, 2));
  c.ctx->Flush();
  CHECK(T, fence_reached(done.p, 2, 5000));

  CHECK(T, dxmt_d3d11_fence_signal(nullptr, 1) == E_INVALIDARG);

  /* Raises from several threads at once leave the fence at the highest,
   * and none sees it below its own right after. */
  Com<ID3D11Fence> race;
  CHECK_HR(T, dev5->CreateFence(0, D3D11_FENCE_FLAG_NONE, __uuidof(ID3D11Fence), (void **)&race));
  std::atomic<bool> below{false};
  std::vector<std::thread> threads;
  for (unsigned t = 0; t < 4; t++)
    threads.emplace_back([&, t] {
      for (uint64_t i = 1; i <= 20000; i++) {
        const uint64_t v = i * 4 + (3 - t);
        if (dxmt_d3d11_fence_signal(race.p, v) != S_OK || race->GetCompletedValue() < v)
          below = true;
      }
    });
  for (auto &th : threads)
    th.join();
  CHECK(T, !below);
  CHECK(T, race->GetCompletedValue() == 20000 * 4 + 3);
}

static void
test_srgb(Ctx &c) {
  const char *T = "srgb_write";
  const UINT W = 32, H = 32;
  Vertex quad[6];
  memcpy(quad, kQuadFull, sizeof(quad));
  for (auto &v : quad) {
    v.color[0] = 0.5f;
    v.color[1] = 0.5f;
    v.color[2] = 0.5f;
  }
  auto img = draw_and_read(
      c, W, H, quad, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_color, sizeof(dxbc_ps_color),
      DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
  );
  CHECK(T, img.size() == W * H * 4, return);
  /* sRGB(0.5) = 0.73536 -> 187.5, so 187 or 188 */
  CHECK(T, px_eq(img, W, 16, 16, 188, 188, 188, 255, 1), log_px(img, W, 16, 16, "center"));
  emit("[CRC] %s.rt = 0x%08x", T, crc32_of(img.data(), img.size()));
}

/* dxmt_d3d11_context_blt: a 4x2 source in which every texel has a colour of
 * its own, so that a turn the wrong way or a mirrored one shows, onto a
 * render target twice its size; each quarter turn; a source rectangle; a
 * conversion to BGRA; a multisampled source and each slice of a multisampled
 * array; and what the contract refuses. */
static void
test_context_blt(Ctx &c) {
  const char *T = "context_blt";
  const UINT SW = 4, SH = 2;
  uint8_t src_px[SW * SH * 4];
  for (UINT y = 0; y < SH; y++)
    for (UINT x = 0; x < SW; x++) {
      uint8_t *p = &src_px[(y * SW + x) * 4];
      p[0] = (uint8_t)(10 + 60 * x);
      p[1] = (uint8_t)(20 + 100 * y);
      p[2] = 200;
      p[3] = 255;
    }
  D3D11_TEXTURE2D_DESC sd = {};
  sd.Width = SW;
  sd.Height = SH;
  sd.MipLevels = 1;
  sd.ArraySize = 1;
  sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  sd.SampleDesc.Count = 1;
  sd.Usage = D3D11_USAGE_IMMUTABLE;
  sd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  D3D11_SUBRESOURCE_DATA init = {src_px, SW * 4, 0};
  Com<ID3D11Texture2D> src;
  CHECK_HR(T, c.device->CreateTexture2D(&sd, &init, &src));

  auto make_target = [&](UINT w, UINT h, DXGI_FORMAT format, UINT samples, Com<ID3D11Texture2D> &tex) {
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = format;
    td.SampleDesc.Count = samples;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(c.device->CreateTexture2D(&td, nullptr, &tex)))
      return false;
    Com<ID3D11RenderTargetView> rtv;
    if (FAILED(c.device->CreateRenderTargetView(tex, nullptr, &rtv)))
      return false;
    const float clear[4] = {0, 0, 0, 0};
    c.ctx->ClearRenderTargetView(rtv, clear);
    return true;
  };
  /* The source texel a destination texel of a w x h picture shows. */
  auto is_src = [&](const std::vector<uint8_t> &img, UINT w, UINT x, UINT y, UINT sx, UINT sy) {
    return px_eq(img, w, x, y, (uint8_t)(10 + 60 * sx), (uint8_t)(20 + 100 * sy), 200, 255, 1);
  };

  /* As it is, twice the size, at (4, 4) of a 16 x 16 target. */
  {
    Com<ID3D11Texture2D> dst;
    CHECK(T, make_target(16, 16, DXGI_FORMAT_R8G8B8A8_UNORM, 1, dst), return);
    const blt_rect dr = {4, 4, 12, 8};
    CHECK(T, dxmt_d3d11_context_blt(c.ctx.p, dst.p, 0, &dr, src.p, 0, nullptr, 0, 1) == 0, return);
    auto img = readback_tex2d(c, dst, 0, 4);
    CHECK(T, img.size() == 16 * 16 * 4, return);
    CHECK(T, is_src(img, 16, 4, 4, 0, 0) && is_src(img, 16, 11, 4, 3, 0), log_px(img, 16, 4, 4, "identity top left"));
    CHECK(T, is_src(img, 16, 4, 7, 0, 1) && is_src(img, 16, 11, 7, 3, 1), log_px(img, 16, 4, 7, "identity bottom left"));
    CHECK(T, is_src(img, 16, 7, 5, 1, 0) && is_src(img, 16, 8, 6, 2, 1), log_px(img, 16, 7, 5, "identity inner"));
    CHECK(T, px_eq(img, 16, 3, 4, 0, 0, 0, 0, 0) && px_eq(img, 16, 12, 7, 0, 0, 0, 0, 0) &&
                 px_eq(img, 16, 4, 3, 0, 0, 0, 0, 0) && px_eq(img, 16, 4, 8, 0, 0, 0, 0, 0),
          log_px(img, 16, 3, 4, "outside the rectangle"));
    emit("[CRC] %s.identity = 0x%08x", T, crc32_of(img.data(), img.size()));
  }
  /* The quarter turns.  The 4 x 2 picture turned is 2 x 4; drawn at twice
   * the size it is 4 x 8.  Each corner of the target shows one corner of
   * the source. */
  {
    static const struct {
      UINT rotation;
      const char *name;
      /* the source texel at the target's top left, top right, bottom left, bottom right */
      UINT tl[2], tr[2], bl[2], br[2];
      UINT w, h;
    } turns[] = {
        {2, "rotate90", {3, 0}, {3, 1}, {0, 0}, {0, 1}, 4, 8},
        {3, "rotate180", {3, 1}, {0, 1}, {3, 0}, {0, 0}, 8, 4},
        {4, "rotate270", {0, 1}, {0, 0}, {3, 1}, {3, 0}, 4, 8},
    };
    for (const auto &t : turns) {
      Com<ID3D11Texture2D> dst;
      CHECK(T, make_target(t.w, t.h, DXGI_FORMAT_R8G8B8A8_UNORM, 1, dst), return);
      CHECK(T, dxmt_d3d11_context_blt(c.ctx.p, dst.p, 0, nullptr, src.p, 0, nullptr, 0, t.rotation) == 0,
            return);
      auto img = readback_tex2d(c, dst, 0, 4);
      CHECK(T, img.size() == t.w * t.h * 4, return);
      const bool ok = is_src(img, t.w, 0, 0, t.tl[0], t.tl[1]) && is_src(img, t.w, t.w - 1, 0, t.tr[0], t.tr[1]) &&
                      is_src(img, t.w, 0, t.h - 1, t.bl[0], t.bl[1]) &&
                      is_src(img, t.w, t.w - 1, t.h - 1, t.br[0], t.br[1]);
      if (!ok) {
        emit("[INFO]   %s", t.name);
        log_px(img, t.w, 0, 0, "top left");
        log_px(img, t.w, t.w - 1, 0, "top right");
        log_px(img, t.w, 0, t.h - 1, "bottom left");
        log_px(img, t.w, t.w - 1, t.h - 1, "bottom right");
      }
      CHECK(T, ok);
      emit("[CRC] %s.%s = 0x%08x", T, t.name, crc32_of(img.data(), img.size()));
    }
  }
  /* A source rectangle (the right half, 2 x 2) converted to BGRA. */
  {
    Com<ID3D11Texture2D> dst;
    CHECK(T, make_target(4, 4, DXGI_FORMAT_B8G8R8A8_UNORM, 1, dst), return);
    const blt_rect sr = {2, 0, 4, 2};
    CHECK(T, dxmt_d3d11_context_blt(c.ctx.p, dst.p, 0, nullptr, src.p, 0, &sr, 0, 1) == 0, return);
    auto img = readback_tex2d(c, dst, 0, 4);
    CHECK(T, img.size() == 4 * 4 * 4, return);
    /* bytes are B, G, R, A */
    CHECK(T, px_eq(img, 4, 0, 0, 200, 20, 10 + 60 * 2, 255, 1) && px_eq(img, 4, 3, 3, 200, 120, 10 + 60 * 3, 255, 1),
          log_px(img, 4, 0, 0, "bgra top left"));
  }
  /* Linear: between two texels the colour is between theirs. */
  {
    Com<ID3D11Texture2D> dst;
    CHECK(T, make_target(16, 2, DXGI_FORMAT_R8G8B8A8_UNORM, 1, dst), return);
    const blt_rect sr = {0, 0, 2, 1};
    CHECK(T, dxmt_d3d11_context_blt(c.ctx.p, dst.p, 0, nullptr, src.p, 0, &sr, 1, 1) == 0, return);
    auto img = readback_tex2d(c, dst, 0, 4);
    CHECK(T, img.size() == 16 * 2 * 4, return);
    const int mid = img[(0 * 16 + 8) * 4];
    CHECK(T, mid > 10 + 5 && mid < 70 - 5, log_px(img, 16, 8, 0, "linear middle"));
    /* ... and none from outside the rectangle: not texel 2 at its right
     * edge, not the second row below it. */
    CHECK(T, px_eq(img, 16, 15, 0, 70, 20, 200, 255, 1) && px_eq(img, 16, 15, 1, 70, 20, 200, 255, 1) &&
                 px_eq(img, 16, 0, 1, 10, 20, 200, 255, 1),
          log_px(img, 16, 15, 1, "linear rectangle edge"));
  }
  /* Linear from a multisampled source: its texels (each the average of its
   * samples) are filtered, inside the source rectangle only.  The source is
   * black in its left half and white in its right. */
  {
    Com<ID3D11Texture2D> ms, dst;
    D3D11_TEXTURE2D_DESC md = {};
    md.Width = 4;
    md.Height = 2;
    md.MipLevels = 1;
    md.ArraySize = 1;
    md.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    md.SampleDesc.Count = 4;
    md.Usage = D3D11_USAGE_DEFAULT;
    md.BindFlags = D3D11_BIND_RENDER_TARGET;
    CHECK_HR(T, c.device->CreateTexture2D(&md, nullptr, &ms));
    Com<ID3D11RenderTargetView> rtv;
    CHECK_HR(T, c.device->CreateRenderTargetView(ms, nullptr, &rtv));
    Com<ID3D11DeviceContext1> ctx1;
    CHECK_HR(T, c.ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), (void **)&ctx1));
    const float black[4] = {0, 0, 0, 1}, white[4] = {1, 1, 1, 1};
    c.ctx->ClearRenderTargetView(rtv, black);
    const D3D11_RECT right = {2, 0, 4, 2};
    ctx1->ClearView(rtv, white, &right, 1);
    CHECK(T, make_target(16, 2, DXGI_FORMAT_R8G8B8A8_UNORM, 1, dst), return);
    CHECK(T, dxmt_d3d11_context_blt(c.ctx.p, dst.p, 0, nullptr, ms.p, 0, nullptr, 1, 1) == 0, return);
    auto img = readback_tex2d(c, dst, 0, 4);
    CHECK(T, img.size() == 16 * 2 * 4, return);
    /* x = 7: halfway between texels 1 and 2 less an eighth */
    const int edge = img[(0 * 16 + 7) * 4];
    CHECK(T, px_eq(img, 16, 0, 0, 0, 0, 0, 255, 1) && px_eq(img, 16, 15, 0, 255, 255, 255, 255, 1) && edge > 64 &&
                 edge < 128,
          log_px(img, 16, 7, 0, "linear multisampled"));
    /* The black half alone: nothing of the white comes in at its edge. */
    const blt_rect left = {0, 0, 2, 2};
    CHECK(T, dxmt_d3d11_context_blt(c.ctx.p, dst.p, 0, nullptr, ms.p, 0, &left, 1, 1) == 0, return);
    img = readback_tex2d(c, dst, 0, 4);
    CHECK(T, img.size() == 16 * 2 * 4, return);
    CHECK(T, px_eq(img, 16, 15, 0, 0, 0, 0, 255, 1), log_px(img, 16, 15, 0, "linear multisampled edge"));
  }
  /* TYPELESS textures blit as their colour formats: an
   * R32G32B32A32_TYPELESS source as FLOAT onto an R10G10B10A2_TYPELESS
   * destination as UNORM. */
  {
    const float fpx[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    D3D11_TEXTURE2D_DESC fd = {};
    fd.Width = 1;
    fd.Height = 1;
    fd.MipLevels = 1;
    fd.ArraySize = 1;
    fd.Format = DXGI_FORMAT_R32G32B32A32_TYPELESS;
    fd.SampleDesc.Count = 1;
    fd.Usage = D3D11_USAGE_IMMUTABLE;
    fd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA finit = {fpx, sizeof(fpx), 0};
    Com<ID3D11Texture2D> fsrc, dst;
    CHECK_HR(T, c.device->CreateTexture2D(&fd, &finit, &fsrc));
    D3D11_TEXTURE2D_DESC td = fd;
    td.Width = 4;
    td.Height = 4;
    td.Format = DXGI_FORMAT_R10G10B10A2_TYPELESS;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &dst));
    CHECK(T, dxmt_d3d11_context_blt(c.ctx.p, dst.p, 0, nullptr, fsrc.p, 0, nullptr, 0, 1) == 0, return);
    auto img = readback_tex2d(c, dst, 0, 4);
    CHECK(T, img.size() == 4 * 4 * 4, return);
    uint32_t v;
    memcpy(&v, &img[(2 * 4 + 2) * 4], 4);
    const int r = v & 0x3ff, g = (v >> 10) & 0x3ff, b = (v >> 20) & 0x3ff, a = v >> 30;
    const bool ok = abs(r - 256) <= 1 && abs(g - 512) <= 1 && abs(b - 767) <= 1 && a == 3;
    if (!ok)
      emit("[INFO]   typeless: r %d g %d b %d a %d", r, g, b, a);
    CHECK(T, ok);
    /* ... but an R32_TYPELESS depth buffer is no colour, either way. */
    Com<ID3D11Texture2D> depth;
    td.Format = DXGI_FORMAT_R32_TYPELESS;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &depth));
    CHECK(T, dxmt_d3d11_context_blt(c.ctx.p, dst.p, 0, nullptr, depth.p, 0, nullptr, 0, 1) != 0);
    CHECK(T, dxmt_d3d11_context_blt(c.ctx.p, depth.p, 0, nullptr, fsrc.p, 0, nullptr, 0, 1) != 0);
  }
  /* A multisampled source is resolved. */
  {
    Com<ID3D11Texture2D> ms, dst;
    D3D11_TEXTURE2D_DESC md = {};
    md.Width = 8;
    md.Height = 8;
    md.MipLevels = 1;
    md.ArraySize = 1;
    md.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    md.SampleDesc.Count = 4;
    md.Usage = D3D11_USAGE_DEFAULT;
    md.BindFlags = D3D11_BIND_RENDER_TARGET;
    CHECK_HR(T, c.device->CreateTexture2D(&md, nullptr, &ms));
    Com<ID3D11RenderTargetView> rtv;
    CHECK_HR(T, c.device->CreateRenderTargetView(ms, nullptr, &rtv));
    const float colour[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    c.ctx->ClearRenderTargetView(rtv, colour);
    CHECK(T, make_target(8, 8, DXGI_FORMAT_R8G8B8A8_UNORM, 1, dst), return);
    CHECK(T, dxmt_d3d11_context_blt(c.ctx.p, dst.p, 0, nullptr, ms.p, 0, nullptr, 0, 1) == 0, return);
    auto img = readback_tex2d(c, dst, 0, 4);
    CHECK(T, img.size() == 8 * 8 * 4, return);
    CHECK(T, px_eq(img, 8, 3, 3, 64, 128, 191, 255, 1), log_px(img, 8, 3, 3, "resolved"));
    /* ... and is not a destination. */
    CHECK(T, dxmt_d3d11_context_blt(c.ctx.p, ms.p, 0, nullptr, src.p, 0, nullptr, 0, 1) != 0);
  }
  /* Refused: a rectangle outside the subresource, an integer format, a
   * filter and a rotation there is none of. */
  {
    Com<ID3D11Texture2D> dst, ui;
    CHECK(T, make_target(8, 8, DXGI_FORMAT_R8G8B8A8_UNORM, 1, dst), return);
    const blt_rect outside = {0, 0, 9, 8};
    CHECK(T, dxmt_d3d11_context_blt(c.ctx.p, dst.p, 0, &outside, src.p, 0, nullptr, 0, 1) != 0);
    CHECK(T, dxmt_d3d11_context_blt(c.ctx.p, dst.p, 0, nullptr, src.p, 0, nullptr, 2, 1) != 0);
    CHECK(T, dxmt_d3d11_context_blt(c.ctx.p, dst.p, 0, nullptr, src.p, 0, nullptr, 0, 5) != 0);
    CHECK(T, dxmt_d3d11_context_blt(c.ctx.p, dst.p, 1, nullptr, src.p, 0, nullptr, 0, 1) != 0);
    D3D11_TEXTURE2D_DESC ud = {};
    ud.Width = 8;
    ud.Height = 8;
    ud.MipLevels = 1;
    ud.ArraySize = 1;
    ud.Format = DXGI_FORMAT_R8G8B8A8_UINT;
    ud.SampleDesc.Count = 1;
    ud.Usage = D3D11_USAGE_DEFAULT;
    ud.BindFlags = D3D11_BIND_RENDER_TARGET;
    CHECK_HR(T, c.device->CreateTexture2D(&ud, nullptr, &ui));
    CHECK(T, dxmt_d3d11_context_blt(c.ctx.p, ui.p, 0, nullptr, src.p, 0, nullptr, 0, 1) != 0);
  }
  /* Each slice of a multisampled array source is its own picture. */
  {
    Com<ID3D11Texture2D> ms, dst;
    D3D11_TEXTURE2D_DESC md = {};
    md.Width = 8;
    md.Height = 8;
    md.MipLevels = 1;
    md.ArraySize = 2;
    md.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    md.SampleDesc.Count = 4;
    md.Usage = D3D11_USAGE_DEFAULT;
    md.BindFlags = D3D11_BIND_RENDER_TARGET;
    CHECK_HR(T, c.device->CreateTexture2D(&md, nullptr, &ms));
    const float colours[2][4] = {{0.25f, 0.5f, 0.75f, 1.0f}, {1.0f, 0.0f, 0.5f, 1.0f}};
    for (UINT slice = 0; slice < 2; slice++) {
      D3D11_RENDER_TARGET_VIEW_DESC rd = {};
      rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY;
      rd.Texture2DMSArray.FirstArraySlice = slice;
      rd.Texture2DMSArray.ArraySize = 1;
      Com<ID3D11RenderTargetView> rtv;
      CHECK_HR(T, c.device->CreateRenderTargetView(ms, &rd, &rtv));
      c.ctx->ClearRenderTargetView(rtv, colours[slice]);
    }
    CHECK(T, make_target(8, 8, DXGI_FORMAT_R8G8B8A8_UNORM, 1, dst), return);
    CHECK(T, dxmt_d3d11_context_blt(c.ctx.p, dst.p, 0, nullptr, ms.p, 1, nullptr, 0, 1) == 0, return);
    auto img = readback_tex2d(c, dst, 0, 4);
    CHECK(T, img.size() == 8 * 8 * 4, return);
    CHECK(T, px_eq(img, 8, 3, 3, 255, 0, 128, 255, 1), log_px(img, 8, 3, 3, "ms array slice 1"));
    CHECK(T, dxmt_d3d11_context_blt(c.ctx.p, dst.p, 0, nullptr, ms.p, 0, nullptr, 0, 1) == 0, return);
    img = readback_tex2d(c, dst, 0, 4);
    CHECK(T, img.size() == 8 * 8 * 4, return);
    CHECK(T, px_eq(img, 8, 3, 3, 64, 128, 191, 255, 1), log_px(img, 8, 3, 3, "ms array slice 0"));
  }
  /* Refused: a destination that is not a render target, and a resource of
   * another device. */
  {
    Com<ID3D11Texture2D> sr_only, dst;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 8;
    td.Height = 8;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &sr_only));
    CHECK(T, dxmt_d3d11_context_blt(c.ctx.p, sr_only.p, 0, nullptr, src.p, 0, nullptr, 0, 1) != 0);

    Ctx other;
    CHECK(T, create_device(other), return);
    Com<ID3D11Texture2D> foreign;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    CHECK_HR(T, other.device->CreateTexture2D(&td, nullptr, &foreign));
    CHECK(T, make_target(8, 8, DXGI_FORMAT_R8G8B8A8_UNORM, 1, dst), return);
    CHECK(T, dxmt_d3d11_context_blt(c.ctx.p, dst.p, 0, nullptr, foreign.p, 0, nullptr, 0, 1) != 0);
    CHECK(T, dxmt_d3d11_context_blt(c.ctx.p, foreign.p, 0, nullptr, src.p, 0, nullptr, 0, 1) != 0);
  }
}

/* BC1 sampling.  8x8 IMMUTABLE BC1 texture = 2x2 blocks, each a solid color;
 * point-sample it over a fullscreen quad and expect one color per quadrant.
 *
 * On devices where Metal has no BC support (iOS < 16.4, A-series GPUs) the
 * formats must not reach Metal at all: CheckFormatSupport reports 0 and
 * creation fails cleanly.  Handing MTLPixelFormatBC1_RGBA (130) to such a
 * device is the `pixelFormat (130) is not a valid MTLPixelFormat' validation
 * abort. */
static void
test_bc1_texture(Ctx &c) {
  const char *T = "bc1_texture";
  UINT support = 0;
  HRESULT hr = c.device->CheckFormatSupport(DXGI_FORMAT_BC1_UNORM, &support);
  bool supported = SUCCEEDED(hr) && (support & D3D11_FORMAT_SUPPORT_TEXTURE2D);
  emit("[INFO] bc1: support=0x%08x -> %s", support, supported ? "supported" : "unsupported");

  /* A solid BC1 block: color0 == color1 (RGB565), all indices 0. */
  auto solid_block = [](uint8_t *out, uint16_t c565) {
    out[0] = (uint8_t)(c565 & 0xff);
    out[1] = (uint8_t)(c565 >> 8);
    out[2] = out[0];
    out[3] = out[1];
    out[4] = out[5] = out[6] = out[7] = 0;
  };
  /* Block row 0: red, green; block row 1: blue, yellow. */
  uint8_t blocks[4][8];
  solid_block(blocks[0], 0xF800);
  solid_block(blocks[1], 0x07E0);
  solid_block(blocks[2], 0x001F);
  solid_block(blocks[3], 0xFFE0);

  D3D11_TEXTURE2D_DESC td = {};
  td.Width = 8;
  td.Height = 8;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_BC1_UNORM;
  td.SampleDesc = {1, 0};
  td.Usage = D3D11_USAGE_IMMUTABLE;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  D3D11_SUBRESOURCE_DATA init = {blocks, 16 /* 2 blocks per row * 8 bytes */, 0};
  Com<ID3D11Texture2D> tex;
  hr = c.device->CreateTexture2D(&td, &init, &tex);
  if (!supported) {
    /* Must fail cleanly -- reaching Metal with a BC pixel format aborts. */
    CHECK(T, FAILED(hr) && !tex);
    return;
  }
  CHECK(T, SUCCEEDED(hr), return);
  CHECK_HR(T, c.device->CreateShaderResourceView(tex, nullptr, &g_srv));
  D3D11_SAMPLER_DESC sd = {};
  sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
  sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  CHECK_HR(T, c.device->CreateSamplerState(&sd, &g_sampler));

  const UINT W = 64, H = 64;
  auto img = draw_and_read(
      c, W, H, kQuadFull, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_tex, sizeof(dxbc_ps_tex),
      DXGI_FORMAT_R8G8B8A8_UNORM, extra_bind_tex
  );
  CHECK(T, img.size() == W * H * 4, return);
  CHECK(T, px_eq(img, W, 16, 16, 255, 0, 0, 255, 1), log_px(img, W, 16, 16, "tl"));
  CHECK(T, px_eq(img, W, 48, 16, 0, 255, 0, 255, 1), log_px(img, W, 48, 16, "tr"));
  CHECK(T, px_eq(img, W, 16, 48, 0, 0, 255, 255, 1), log_px(img, W, 16, 48, "bl"));
  CHECK(T, px_eq(img, W, 48, 48, 255, 255, 0, 255, 1), log_px(img, W, 48, 48, "br"));
  emit("[CRC] %s.rt = 0x%08x", T, crc32_of(img.data(), img.size()));

  /* Same content through the other upload paths; each draw must match the
   * IMMUTABLE image bit-for-bit. */
  auto ref = img;

  /* UpdateSubresource on a DEFAULT texture */
  {
    const char *T2 = "bc1_update";
    td.Usage = D3D11_USAGE_DEFAULT;
    Com<ID3D11Texture2D> tex2;
    CHECK_HR(T2, c.device->CreateTexture2D(&td, nullptr, &tex2));
    c.ctx->UpdateSubresource(tex2, 0, nullptr, blocks, 16, 0);
    g_srv.p->Release();
    g_srv.p = nullptr;
    CHECK_HR(T2, c.device->CreateShaderResourceView(tex2, nullptr, &g_srv));
    auto img2 = draw_and_read(
        c, W, H, kQuadFull, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_tex, sizeof(dxbc_ps_tex),
        DXGI_FORMAT_R8G8B8A8_UNORM, extra_bind_tex
    );
    CHECK(T2, img2 == ref);
  }

  /* Rebind a texture as PS resource 0 and draw the reference quad. */
  auto draw_tex = [&](ID3D11Texture2D *t) -> std::vector<uint8_t> {
    if (g_srv.p) {
      g_srv.p->Release();
      g_srv.p = nullptr;
    }
    if (FAILED(c.device->CreateShaderResourceView(t, nullptr, &g_srv)))
      return {};
    return draw_and_read(
        c, W, H, kQuadFull, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_tex, sizeof(dxbc_ps_tex),
        DXGI_FORMAT_R8G8B8A8_UNORM, extra_bind_tex
    );
  };

  /* STAGING texture written through Map, copied into a DEFAULT texture */
  {
    const char *T2 = "bc1_staging_copy";
    D3D11_TEXTURE2D_DESC sd2 = td;
    sd2.Usage = D3D11_USAGE_STAGING;
    sd2.BindFlags = 0;
    sd2.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    Com<ID3D11Texture2D> stage;
    CHECK_HR(T2, c.device->CreateTexture2D(&sd2, nullptr, &stage));
    D3D11_MAPPED_SUBRESOURCE map = {};
    CHECK_HR(T2, c.ctx->Map(stage, 0, D3D11_MAP_WRITE, 0, &map));
    /* two block rows of 2 blocks (8 bytes each) */
    for (unsigned row = 0; row < 2; row++)
      memcpy((char *)map.pData + row * map.RowPitch, blocks[row * 2], 16);
    c.ctx->Unmap(stage, 0);
    td.Usage = D3D11_USAGE_DEFAULT;
    Com<ID3D11Texture2D> tex3;
    CHECK_HR(T2, c.device->CreateTexture2D(&td, nullptr, &tex3));
    c.ctx->CopyResource(tex3, stage);
    CHECK(T2, draw_tex(tex3) == ref);
  }

  /* DYNAMIC texture created with initial data: the creation path uploads
   * through replaceRegion, which must decompress under BC emulation. */
  {
    const char *T2 = "bc1_dynamic_init";
    D3D11_TEXTURE2D_DESC dd = td;
    dd.Usage = D3D11_USAGE_DYNAMIC;
    dd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    dd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    Com<ID3D11Texture2D> dtex;
    CHECK_HR(T2, c.device->CreateTexture2D(&dd, &init, &dtex));
    CHECK(T2, draw_tex(dtex) == ref);
  }

  /* DYNAMIC texture filled through Map(WRITE_DISCARD)/Unmap. */
  {
    const char *T2 = "bc1_dynamic_map";
    D3D11_TEXTURE2D_DESC dd = td;
    dd.Usage = D3D11_USAGE_DYNAMIC;
    dd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    dd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    Com<ID3D11Texture2D> dtex;
    CHECK_HR(T2, c.device->CreateTexture2D(&dd, nullptr, &dtex));
    D3D11_MAPPED_SUBRESOURCE map = {};
    CHECK_HR(T2, c.ctx->Map(dtex, 0, D3D11_MAP_WRITE_DISCARD, 0, &map));
    for (unsigned row = 0; row < 2; row++)
      memcpy((char *)map.pData + row * map.RowPitch, blocks[row * 2], 16);
    c.ctx->Unmap(dtex, 0);
    CHECK(T2, draw_tex(dtex) == ref);
  }

  /* DYNAMIC texture written on a DEFERRED context: the Unmap must read the
   * allocation the deferred Map handed out, not the immediate name. */
  {
    const char *T2 = "bc1_dynamic_deferred";
    D3D11_TEXTURE2D_DESC dd = td;
    dd.Usage = D3D11_USAGE_DYNAMIC;
    dd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    dd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    Com<ID3D11Texture2D> dtex;
    CHECK_HR(T2, c.device->CreateTexture2D(&dd, nullptr, &dtex));
    Com<ID3D11DeviceContext> def;
    CHECK_HR(T2, c.device->CreateDeferredContext(0, &def));
    D3D11_MAPPED_SUBRESOURCE map = {};
    CHECK_HR(T2, def->Map(dtex, 0, D3D11_MAP_WRITE_DISCARD, 0, &map));
    for (unsigned row = 0; row < 2; row++)
      memcpy((char *)map.pData + row * map.RowPitch, blocks[row * 2], 16);
    def->Unmap(dtex, 0);
    Com<ID3D11CommandList> cl;
    CHECK_HR(T2, def->FinishCommandList(FALSE, &cl));
    c.ctx->ExecuteCommandList(cl, FALSE);
    CHECK(T2, draw_tex(dtex) == ref);
  }

  /* A staging->default copy recorded on a DEFERRED context samples the
   * staging contents at ExecuteCommandList time, not at record time. */
  {
    const char *T2 = "bc1_staging_late_write";
    D3D11_TEXTURE2D_DESC sd2 = td;
    sd2.Usage = D3D11_USAGE_STAGING;
    sd2.BindFlags = 0;
    sd2.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    Com<ID3D11Texture2D> stage;
    CHECK_HR(T2, c.device->CreateTexture2D(&sd2, nullptr, &stage));
    td.Usage = D3D11_USAGE_DEFAULT;
    Com<ID3D11Texture2D> dst;
    CHECK_HR(T2, c.device->CreateTexture2D(&td, nullptr, &dst));
    Com<ID3D11DeviceContext> def;
    CHECK_HR(T2, c.device->CreateDeferredContext(0, &def));
    def->CopyResource(dst, stage); /* recorded while `stage` is still empty */
    D3D11_MAPPED_SUBRESOURCE map = {};
    CHECK_HR(T2, c.ctx->Map(stage, 0, D3D11_MAP_WRITE, 0, &map));
    for (unsigned row = 0; row < 2; row++)
      memcpy((char *)map.pData + row * map.RowPitch, blocks[row * 2], 16);
    c.ctx->Unmap(stage, 0);
    Com<ID3D11CommandList> cl;
    CHECK_HR(T2, def->FinishCommandList(FALSE, &cl));
    c.ctx->ExecuteCommandList(cl, FALSE);
    CHECK(T2, draw_tex(dst) == ref);
  }

  /* Reinterpreting upload: BC1 blocks staged as R32G32_UINT texels (one
   * texel per block) copied into a BC1 texture -- the texture-streaming
   * alias trick MSDN permits for CopySubresourceRegion. */
  {
    const char *T2 = "bc1_uint_alias_upload";
    D3D11_TEXTURE2D_DESC ud = {};
    ud.Width = 2;
    ud.Height = 2;
    ud.MipLevels = 1;
    ud.ArraySize = 1;
    ud.Format = DXGI_FORMAT_R32G32_UINT;
    ud.SampleDesc = {1, 0};
    ud.Usage = D3D11_USAGE_STAGING;
    ud.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    Com<ID3D11Texture2D> alias;
    CHECK_HR(T2, c.device->CreateTexture2D(&ud, nullptr, &alias));
    D3D11_MAPPED_SUBRESOURCE map = {};
    CHECK_HR(T2, c.ctx->Map(alias, 0, D3D11_MAP_WRITE, 0, &map));
    for (unsigned row = 0; row < 2; row++)
      memcpy((char *)map.pData + row * map.RowPitch, blocks[row * 2], 16);
    c.ctx->Unmap(alias, 0);
    td.Usage = D3D11_USAGE_DEFAULT;
    Com<ID3D11Texture2D> dst;
    CHECK_HR(T2, c.device->CreateTexture2D(&td, nullptr, &dst));
    c.ctx->CopySubresourceRegion(dst, 0, 0, 0, 0, alias, 0, nullptr);
    CHECK(T2, draw_tex(dst) == ref);
  }

  /* STAGING -> STAGING copy keeps the block layout on both sides. */
  {
    const char *T2 = "bc1_staging_to_staging";
    D3D11_TEXTURE2D_DESC sd2 = td;
    sd2.Usage = D3D11_USAGE_STAGING;
    sd2.BindFlags = 0;
    sd2.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    Com<ID3D11Texture2D> src;
    CHECK_HR(T2, c.device->CreateTexture2D(&sd2, nullptr, &src));
    D3D11_MAPPED_SUBRESOURCE map = {};
    CHECK_HR(T2, c.ctx->Map(src, 0, D3D11_MAP_WRITE, 0, &map));
    for (unsigned row = 0; row < 2; row++)
      memcpy((char *)map.pData + row * map.RowPitch, blocks[row * 2], 16);
    c.ctx->Unmap(src, 0);
    sd2.CPUAccessFlags = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;
    Com<ID3D11Texture2D> dst;
    CHECK_HR(T2, c.device->CreateTexture2D(&sd2, nullptr, &dst));
    c.ctx->CopyResource(dst, src);
    CHECK_HR(T2, c.ctx->Map(dst, 0, D3D11_MAP_READ, 0, &map));
    bool same = true;
    for (unsigned row = 0; row < 2 && same; row++)
      same = memcmp((char *)map.pData + row * map.RowPitch, blocks[row * 2], 16) == 0;
    c.ctx->Unmap(dst, 0);
    CHECK(T2, same);
  }

  /* FORMAT_SUPPORT2 must not advertise typed-UAV/atomic ops for BC formats
   * (under emulation the stand-in's capabilities must not leak through). */
  {
    const char *T2 = "bc_format_support2";
    D3D11_FEATURE_DATA_FORMAT_SUPPORT2 fs2 = {DXGI_FORMAT_BC7_UNORM, 0};
    HRESULT hr2 = c.device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &fs2, sizeof(fs2));
    emit("[INFO] bc7 format_support2 = 0x%08x (hr=0x%08x)", fs2.OutFormatSupport2, (unsigned)hr2);
    const UINT uav_bits = D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE |
                          D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_ADD | D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_BITWISE_OPS |
                          D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_EXCHANGE;
    CHECK(T2, SUCCEEDED(hr2) && (fs2.OutFormatSupport2 & uav_bits) == 0);
  }

  g_srv.p->Release();
  g_srv.p = nullptr;
  g_sampler.p->Release();
  g_sampler.p = nullptr;
}


/* Embedder-shared DYNAMIC buffer storage (dxmt_d3d11_buffer_bind_external_fd):
 * Map(WRITE_DISCARD) renames onto the shared allocations, the GPU reads what
 * was written through the embedder's own mapping, NO_OVERWRITE stays on the
 * current allocation, a DISCARD with no shared allocation free still succeeds
 * on device memory (no cookie), and that device memory is not reused once the
 * buffer has shared allocations. */
static void
test_dynamic_external(Ctx &c) {
  const char *T = "dynamic_external";
  const UINT N = 1u << 20;
  auto make_shm = [&](void **mapping) -> int {
    char name[64];
    snprintf(name, sizeof(name), "/dxmt-test-%d-%x", getpid(), (unsigned)arc4random());
    int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0)
      return -1;
    shm_unlink(name);
    if (ftruncate(fd, N) != 0) {
      close(fd);
      return -1;
    }
    *mapping = mmap(nullptr, N, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (*mapping == MAP_FAILED) {
      close(fd);
      return -1;
    }
    return fd;
  };
  std::vector<uint8_t> pattern(N), pattern2(N);
  for (UINT i = 0; i < N; i++) {
    pattern[i] = (uint8_t)(i * 2654435761u >> 13);
    pattern2[i] = (uint8_t)(i * 40503u >> 7);
  }

  D3D11_BUFFER_DESC bd = {};
  bd.ByteWidth = N;
  bd.Usage = D3D11_USAGE_DYNAMIC;
  bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  Com<ID3D11Buffer> dbuf;
  CHECK_HR(T, c.device->CreateBuffer(&bd, nullptr, &dbuf));

  void *shm0 = nullptr, *shm1 = nullptr;
  int fd0 = make_shm(&shm0), fd1 = make_shm(&shm1);
  CHECK(T, fd0 >= 0 && fd1 >= 0);
  if (fd0 < 0 || fd1 < 0)
    return;

  auto map = [&](D3D11_MAP type, D3D11_MAPPED_SUBRESOURCE &m) -> uint32_t {
    uint32_t cookie = ~0u;
    if (FAILED(c.ctx->Map(dbuf, 0, type, 0, &m)))
      return 0xbad;
    if (dxmt_d3d11_buffer_external_cookie(dbuf, m.pData, &cookie) != 0)
      cookie = ~0u;
    return cookie;
  };
  D3D11_MAPPED_SUBRESOURCE m = {};

  /* Before any bind the buffer renames onto device memory. */
  CHECK(T, map(D3D11_MAP_WRITE_DISCARD, m) == ~0u);
  memcpy(m.pData, pattern.data(), N);
  c.ctx->Unmap(dbuf, 0);

  /* An object smaller than the length named is refused, not mapped past
   * its end. */
  CHECK(T, FAILED((HRESULT)dxmt_d3d11_buffer_bind_external_fd(dbuf, fd0, N + (uint64_t)getpagesize(), 5)));
  CHECK_HR(T, (HRESULT)dxmt_d3d11_buffer_bind_external_fd(dbuf, fd0, N, 7));
  CHECK_HR(T, (HRESULT)dxmt_d3d11_buffer_bind_external_fd(dbuf, fd1, N, 9));
  auto rb = readback_buffer(c, dbuf);
  CHECK(T, rb == pattern);

  /* The next rename takes the first queued shared allocation; the GPU reads
   * what the Map wrote, which is the embedder's mapping. */
  CHECK(T, map(D3D11_MAP_WRITE_DISCARD, m) == 7);
  memcpy(m.pData, pattern2.data(), N);
  c.ctx->Unmap(dbuf, 0);
  CHECK(T, memcmp(shm0, pattern2.data(), N) == 0);
  rb = readback_buffer(c, dbuf);
  CHECK(T, rb == pattern2);

  /* NO_OVERWRITE stays on it; a write through the embedder's mapping alone
   * reaches the GPU. */
  CHECK(T, map(D3D11_MAP_WRITE_NO_OVERWRITE, m) == 7);
  c.ctx->Unmap(dbuf, 0);
  memcpy(shm0, pattern.data(), N / 2);
  rb = readback_buffer(c, dbuf);
  CHECK(T, memcmp(rb.data(), pattern.data(), N / 2) == 0 && memcmp(rb.data() + N / 2, pattern2.data() + N / 2, N / 2) == 0);

  /* Every command buffer has completed: the free device-memory allocation
   * is dropped rather than reused, so the rename takes the other shared one. */
  CHECK(T, map(D3D11_MAP_WRITE_DISCARD, m) == 9);
  c.ctx->Unmap(dbuf, 0);

  /* Nothing completed since: no shared allocation is free, and the Map
   * still succeeds on device memory, which carries no cookie. */
  CHECK(T, map(D3D11_MAP_WRITE_DISCARD, m) == ~0u);
  memcpy(m.pData, pattern.data(), N);
  c.ctx->Unmap(dbuf, 0);
  rb = readback_buffer(c, dbuf);
  CHECK(T, rb == pattern);

  /* Both shared allocations are free again and come back in rename order. */
  CHECK(T, map(D3D11_MAP_WRITE_DISCARD, m) == 7);
  c.ctx->Unmap(dbuf, 0);
  CHECK(T, map(D3D11_MAP_WRITE_DISCARD, m) == 9);
  c.ctx->Unmap(dbuf, 0);

  /* Rejections: a backing too small for the buffer, and an unaligned one. */
  CHECK(T, dxmt_d3d11_buffer_bind_external_fd(dbuf, fd0, N / 2, 11) != 0);
  CHECK(T, dxmt_d3d11_buffer_bind_external_fd(dbuf, fd0, N - 1, 11) != 0);

  munmap(shm0, N);
  munmap(shm1, N);
  close(fd0);
  close(fd1);
}

int
main(int argc, char **argv) {
  g_out = stdout;
  std::string out_path;
  if (argc > 1) {
    out_path = argv[1];
  } else if (const char *home = getenv("HOME")) {
    /* On the sandboxed platforms results also go to Documents so they can be
     * pulled off the device; harmless on a Mac when no path is given. */
    out_path = std::string(home) + "/Documents/dxmt_results.txt";
    /* Mirror stderr there too: Metal validation aborts print the failure
     * reason to stderr, and syslog redacts it as <private>. */
    std::string err_path = std::string(home) + "/Documents/dxmt_stderr.txt";
    FILE *ef = fopen(err_path.c_str(), "w");
    if (ef) {
      setvbuf(ef, nullptr, _IONBF, 0);
      dup2(fileno(ef), 2);
    }
  }
  if (!out_path.empty()) {
    FILE *f = fopen(out_path.c_str(), "w");
    if (f)
      g_out = f;
    else
      fprintf(stderr, "cannot open %s, using stdout\n", out_path.c_str());
  }
#if defined(__APPLE__)
  emit("[INFO] dxmt-native d3d11 offscreen suite");
#endif

  Ctx c;
  if (!create_device(c)) {
    emit("[SUMMARY] passed=0 failed=1 (no device)");
    return 1;
  }
  g_passes++;
  emit("[PASS] device_create");

  test_device_info(c);
  test_format_support(c);
  test_format_support2(c);
  test_buffer_roundtrip(c);
  test_dynamic_external(c);
  test_texture_roundtrip(c);
  test_staging_update(c);
  test_draw_basic(c);
  test_compat_shapes(c);
  test_draw_deferred(c);
  test_draw_last_vertex_slot(c);
  test_draw_cbuffer(c);
  test_draw_textured(c);
  test_draw_instanced(c);
  test_depth(c);
  test_blend_additive(c);
  test_msaa_resolve(c);
  test_compute(c);
  test_typed_buffer_srv_bgra8(c);
  test_query_event(c);
  test_fence_event(c);
  test_fence_event_release(c);
  test_fence_cpu_signal(c);
  test_srgb(c);
  test_context_blt(c);
  test_bc1_texture(c);

  emit("[SUMMARY] passed=%d failed=%d", g_passes, g_fails);
  if (g_out != stdout)
    fclose(g_out);
  return g_fails;
}
