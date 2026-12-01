#pragma once
#include "com/com_guid.hpp"
#include "d3d11.h"

struct MTL_TEMPORAL_UPSCALE_D3D11_DESC {
  UINT InputContentWidth; // can be 0, which means full width
  UINT InputContentHeight; // can be 0, which means full height
  BOOL AutoExposure;
  BOOL InReset;
  BOOL DepthReversed;
  BOOL MotionVectorInDisplayRes;
  ID3D11Resource *Color;
  ID3D11Resource *Depth;
  ID3D11Resource *MotionVector;
  ID3D11Resource *Output;
  FLOAT MotionVectorScaleX;
  FLOAT MotionVectorScaleY;
  FLOAT PreExposure;
  ID3D11Resource *ExposureTexture;
  FLOAT JitterOffsetX;
  FLOAT JitterOffsetY;
};

DEFINE_COM_INTERFACE("43ace3ce-1956-448b-a4eb-aee68bdeb283",
                     IMTLD3D11ContextExt)
    : public IUnknown{
   virtual void STDMETHODCALLTYPE TemporalUpscale(const MTL_TEMPORAL_UPSCALE_D3D11_DESC *pDesc) = 0;
   virtual void STDMETHODCALLTYPE BeginUAVOverlap() = 0;
   virtual void STDMETHODCALLTYPE EndUAVOverlap() = 0;
};

typedef enum MTL_FEATURE {
  MTL_FEATURE_METALFX_TEMPORAL_SCALER = 0,
} MTL_FEATURE;

DEFINE_COM_INTERFACE("19a8e35a-38be-418f-94e3-9f7323936870", IMTLD3D11ContextExt1) : public IMTLD3D11ContextExt {
  virtual HRESULT STDMETHODCALLTYPE CheckFeatureSupport(
      MTL_FEATURE Feature, void *pFeatureSupportData, UINT FeatureSupportDataSize
  ) = 0;
};

/* Filter of IMTLD3D11ContextExt2::Blt. */
typedef enum MTL_BLT_FILTER {
  MTL_BLT_FILTER_POINT = 0,
  MTL_BLT_FILTER_LINEAR = 1,
} MTL_BLT_FILTER;

DEFINE_COM_INTERFACE("d3923e86-e07e-4404-aa79-2bff6ea4ca2c", IMTLD3D11ContextExt2) : public IMTLD3D11ContextExt1 {
  /* One subresource rectangle onto another, scaled, converted and turned,
   * with none of the context's D3D11 state touched.  The immediate context
   * only; 2D colour textures which are not integer or block compressed; a
   * single-sampled destination, a multisampled source is resolved.  A NULL
   * rectangle is the whole subresource.  Rotation is a DXGI_MODE_ROTATION:
   * ROTATE90 turns the picture a quarter turn counter-clockwise (the
   * source's top left corner at the destination's bottom left), ROTATE270
   * a quarter turn clockwise. */
  virtual HRESULT STDMETHODCALLTYPE Blt(
      ID3D11Resource *pDstResource, UINT DstSubresource, const RECT *pDstRect, ID3D11Resource *pSrcResource,
      UINT SrcSubresource, const RECT *pSrcRect, MTL_BLT_FILTER Filter, DXGI_MODE_ROTATION Rotation
  ) = 0;
};

DEFINE_COM_INTERFACE("efc77ae6-2179-4c0a-b844-7661ca0dcde7", IMTLD3D11DeviceExt)
    : public IUnknown {
  virtual void STDMETHODCALLTYPE SetShaderExtensionSlot(UINT Slot) = 0;
};
