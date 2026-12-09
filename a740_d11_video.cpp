/*
 * Adreno 740 Pure-DXVK WDDM D3D11.1 Hardware Video Decoder & GPU Video Processor DDI
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Implements ALL 81 entries of D3D11_1DDI_VIDEODEVICEFUNCS with ZERO NULL pointers
 * and ZERO Gallium dependencies:
 *   - Hardware Decode via \\.\QcomIris (SM8550 Iris v3 VPU):
 *       H.264 VLD (NoFGT + FGT, NV12), HEVC Main (NV12) & Main10 (NV12/P010),
 *       VP9 Profile 0 (NV12) & Profile 2 10-bit (NV12/P010), AV1 Profile 0 (NV12/P010).
 *     Reads bitstream via DXVK_ReadBufferBytes -> iris_normalize_bitstream() ->
 *     IOCTL_IRIS_DECODE_FRAME -> direct NV12/P010 multi-plane upload into DXVK
 *     ID3D11Texture2D array slice via ID3D11DeviceContext1::UpdateSubresource.
 *   - GPU-Accelerated Video Processor via DXVK's native Vulkan ID3D11VideoDevice &
 *     ID3D11VideoContext (NV12/P010 -> BGRA8/BGRX8/RGBA8/R10G10B10A2, BT.601/709/2020,
 *     scaling, cropping, alpha, rotation, multi-stream compositing).
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "a740_d11_common.h"
#include "a740_dxvk.h"
#include "win_iris_ioctl.h"
#include "iris_bitstream_norm.h"
#include "a740_dxva_synth.h"

static_assert(A740_IRIS_CODEC_H264 == IRIS_CODEC_H264, "H264 codec enum mismatch");
static_assert(A740_IRIS_CODEC_HEVC == IRIS_CODEC_HEVC, "HEVC codec enum mismatch");
static_assert(A740_IRIS_CODEC_VP9  == IRIS_CODEC_VP9,  "VP9 codec enum mismatch");
static_assert(A740_IRIS_CODEC_AV1  == IRIS_CODEC_AV1,  "AV1 codec enum mismatch");

/* =========================================================================
 * Private Driver Objects
 * ========================================================================= */
struct A740VideoDecoderOutputView {
    A740D11Resource *pRes;
    GUID             decodeProfile;
    UINT             mipSlice;
    UINT             firstArraySlice;
    UINT             arraySize;
};

#define A740_VIDEO_PENDING_SLOTS 32u

struct A740PendingDpbSlot {
    uint64_t        tag;
    ID3D11Resource *pResource;
    UINT            width;
    UINT            height;
    DXGI_FORMAT     format;
    UINT            mipLevels;
    UINT            mipSlice;
    UINT            firstArraySlice;
};

struct A740VideoZcSlot {
    VkBuffer       vkBuf;
    VkDeviceMemory vkMem;
    uint32_t       gemHandle;
    uint32_t       size;
    void          *dxvkBuf;
    bool           heldByGpu;
    uint64_t       copySeq;
};

struct A740VideoDecoder {
    D3D11_1DDI_VIDEO_DECODER_DESC   desc;
    D3D11_1DDI_VIDEO_DECODER_CONFIG config;
    uint32_t                        codec;
    bool                            is10Bit;
    bool                            zcEnabled;
    HANDLE                          hDev;
    uint32_t                        sessionHandle;
    uint32_t                        outStride;
    uint32_t                        outHeight;
    uint32_t                        zcBufCount;
    uint32_t                        zcHwQueued;
    uint64_t                        frameIdx;
    A740VideoDecoderOutputView     *activeView;
    A740PendingDpbSlot              pending[A740_VIDEO_PENDING_SLOTS];
    A740VideoZcSlot                 zcBufs[IRIS_ZC_MAX_BUFS];
    uint8_t                        *ppBuf;
    size_t                          ppCap;
    size_t                          ppLen;
    uint8_t                        *qmBuf;
    size_t                          qmCap;
    size_t                          qmLen;
    uint8_t                        *scBuf;
    size_t                          scCap;
    size_t                          scLen;
    uint8_t                        *bsBuf;
    size_t                          bsCap;
    size_t                          bsLen;
    uint8_t                        *normBuf;
    size_t                          normCap;
    uint8_t                        *ioBuf;
    size_t                          ioCap;
    uint8_t                        *packBuf;
    size_t                          packCap;
};

struct A740VideoProcessorEnum {
    D3D11_1DDI_VIDEO_PROCESSOR_CONTENT_DESC desc;
    ID3D11VideoProcessorEnumerator         *dxvkEnum;
};

struct A740VideoProcessorInputView {
    A740D11Resource                      *pRes;
    ID3D11Resource                       *boundResource;
    ID3D11VideoProcessorEnumerator       *dxvkEnum;
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC desc;
    UINT                                  mipSlice;
    UINT                                  firstArraySlice;
    UINT                                  arraySize;
    ID3D11VideoProcessorInputView        *dxvkView;
};

struct A740VideoProcessorOutputView {
    A740D11Resource                       *pRes;
    ID3D11Resource                        *boundResource;
    ID3D11VideoProcessorEnumerator        *dxvkEnum;
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC desc;
    UINT                                   mipSlice;
    UINT                                   firstArraySlice;
    UINT                                   arraySize;
    ID3D11VideoProcessorOutputView        *dxvkView;
};

struct A740VideoProcessor {
    D3D11_1DDI_VIDEO_PROCESSOR_CONTENT_DESC desc;
    ID3D11VideoProcessor                   *dxvkVP;
};

static HANDLE a740_open_iris_device(void) {
    HANDLE h = CreateFileW(QCOM_IRIS_DEVICE_PATH, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        h = CreateFileW(QCOM_IRIS_LEGACY_DEVICE_PATH, GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL, NULL);
    }
    return h;
}

static inline A740D11Device *cast_dev(D3D10DDI_HDEVICE h) {
    return static_cast<A740D11Device *>(h.pDrvPrivate);
}

static inline A740D11Resource *cast_res(D3D10DDI_HRESOURCE h) {
    return static_cast<A740D11Resource *>(h.pDrvPrivate);
}

/* =========================================================================
 * Video Decoder DDI (SM8550 Iris v3 VPU -> DXVK NV12/P010 ID3D11Texture2D)
 * ========================================================================= */

static bool a740_video_decode_enabled(void) {
    static int s_cached = -1;
    if (s_cached < 0) {
        char buf[16];
        /* Default ON: SM8550 Iris v3 hardware decode (H.264 / HEVC Main & Main10 /
         * VP9 Profile 0 & 2) runs with HFI_PROP_DECODE_ORDER_OUTPUT=1
         * (WIN_IRIS_OPEN_FLAG_DECODE_ORDER) + timestamp-tagged DPB slice matching
         * so B-frame streams decode in hardware with zero display-order jitter.
         * Set ADRENO_D3D11_VIDEO_ENABLE_IRIS_DECODE=0 only for A/B diagnostics. */
        DWORD n = GetEnvironmentVariableA("ADRENO_D3D11_VIDEO_ENABLE_IRIS_DECODE", buf, sizeof(buf));
        s_cached = (n > 0 && buf[0] == '0') ? 0 : 1;
    }
    return s_cached != 0;
}

static bool a740_video_zc_enabled(void) {
    static int s_zc = -1;
    if (s_zc < 0) {
        char buf[16];
        DWORD n = GetEnvironmentVariableA("ADRENO_D3D11_VIDEO_ZC", buf, sizeof(buf));
        s_zc = (n > 0 && buf[0] == '0') ? 0 : 1;
    }
    return s_zc != 0;
}

static bool a740_video_av1_dxva_enabled(void) {
    static int s_cached = -1;
    if (s_cached < 0) {
        char buf[16];
        /* Microsoft DXVA AV1 supplies raw tile payloads without OBU_FRAME_HEADER;
         * SM8550 Iris v3 is a stateful frame-level OBU decoder (full AV1 HW
         * decode is exposed via WinQcomIrisMft Media Foundation MFT). Keep
         * tile-only DXVA AV1 opt-in so browsers/players never render green frames. */
        DWORD n = GetEnvironmentVariableA("ADRENO_D3D11_VIDEO_ENABLE_AV1_DXVA", buf, sizeof(buf));
        s_cached = (n > 0 && buf[0] == '1') ? 1 : 0;
    }
    return s_cached != 0;
}

static UINT a740_video_active_profile_count(void) {
    if (!a740_video_decode_enabled())
        return 0u;
    /* Profiles 0..5: H.264 (NoFGT/FGT), HEVC (Main/Main10), VP9 (Profile 0/2).
     * Profile 6 (AV1 DXVA tile-only) is opt-in only. */
    return a740_video_av1_dxva_enabled() ? A740_VIDEO_PROFILE_COUNT : (A740_VIDEO_PROFILE_COUNT - 1u);
}

static VOID APIENTRY Video_GetDecoderProfileCount(D3D10DDI_HDEVICE hDevice, UINT *pCount) {
    (void)hDevice;
    if (pCount)
        *pCount = a740_video_active_profile_count();
}

static VOID APIENTRY Video_GetDecoderProfile(D3D10DDI_HDEVICE hDevice, UINT Index, GUID *pGuid) {
    (void)hDevice;
    if (!pGuid)
        return;
    const A740Guid16 *g = (Index < a740_video_active_profile_count())
                              ? a740_d11_video_profile_at(Index)
                              : NULL;
    if (g)
        memcpy(pGuid, g, sizeof(*pGuid));
    else
        memset(pGuid, 0, sizeof(*pGuid));
}

static VOID APIENTRY Video_CheckDecoderFormat(
    D3D10DDI_HDEVICE hDevice, const GUID *pGuid, DXGI_FORMAT Format, BOOL *pSupported)
{
    (void)hDevice;
    if (!pSupported)
        return;
    uint32_t codec = 0xFFFFFFFFu;
    if (!a740_video_decode_enabled() ||
        !a740_d11_video_profile_to_codec(pGuid, &codec, NULL) ||
        (codec == A740_IRIS_CODEC_AV1 && !a740_video_av1_dxva_enabled())) {
        *pSupported = FALSE;
        return;
    }
    *pSupported = a740_d11_video_format_supported(pGuid, (uint32_t)Format) ? TRUE : FALSE;
}

static VOID APIENTRY Video_GetDecoderConfigCount(
    D3D10DDI_HDEVICE hDevice, const D3D11_1DDI_VIDEO_DECODER_DESC *pDesc, UINT *pCount)
{
    (void)hDevice;
    if (!pCount)
        return;
    if (!pDesc ||
        !a740_video_decode_enabled() ||
        !a740_d11_video_format_supported(&pDesc->Guid, (uint32_t)pDesc->OutputFormat) ||
        pDesc->SampleWidth < 64u || pDesc->SampleHeight < 64u ||
        pDesc->SampleWidth > 4096u || pDesc->SampleHeight > 2304u) {
        *pCount = 0;
        return;
    }
    *pCount = 1;
}

static VOID APIENTRY Video_GetDecoderConfig(
    D3D10DDI_HDEVICE hDevice, const D3D11_1DDI_VIDEO_DECODER_DESC *pDesc,
    UINT Index, D3D11_1DDI_VIDEO_DECODER_CONFIG *pConfig)
{
    (void)hDevice; (void)Index;
    if (!pConfig)
        return;
    memset(pConfig, 0, sizeof(*pConfig));
    memcpy(&pConfig->guidConfigBitstreamEncryption, &kA740DxvaNoEncrypt, sizeof(GUID));
    memcpy(&pConfig->guidConfigMBcontrolEncryption, &kA740DxvaNoEncrypt, sizeof(GUID));
    memcpy(&pConfig->guidConfigResidDiffEncryption, &kA740DxvaNoEncrypt, sizeof(GUID));
    uint32_t codec = A740_IRIS_CODEC_H264;
    if (pDesc)
        (void)a740_d11_video_profile_to_codec(&pDesc->Guid, &codec, NULL);
    /* Microsoft DXVA spec: H.264 short-format VLD may report ConfigBitstreamRaw = 2
     * (FFmpeg accepts 2 for H.264 only). HEVC/VP9/AV1 must report 1 (complete-frame
     * bitstream mode): both FFmpeg (dxva_get_decoder_configuration) and VLC reject
     * a HEVC config with ConfigBitstreamRaw=2 and fail with
     * "No valid decoder configuration available" / "Failed to find a supported
     * decoder configuration", which forced all HEVC playback onto software decode.
     * The actual submitted buffers are identical (PICTURE_PARAMETERS + optional QM +
     * BITSTREAM + SLICE_CONTROL), so this only fixes decoder acceptance. */
    pConfig->ConfigBitstreamRaw =
        (codec == A740_IRIS_CODEC_H264) ? 2u : 1u;
    pConfig->ConfigMinRenderTargetBuffCount = 4u;
}

static VOID APIENTRY Video_GetDecoderBufferTypeCount(
    D3D10DDI_HDEVICE hDevice, const D3D11_1DDI_VIDEO_DECODER_DESC *pDesc, UINT *pCount)
{
    (void)hDevice;
    if (!pCount)
        return;
    uint32_t codec = A740_IRIS_CODEC_H264;
    if (pDesc && a740_d11_video_profile_to_codec(&pDesc->Guid, &codec, NULL) &&
        (codec == A740_IRIS_CODEC_VP9 || codec == A740_IRIS_CODEC_AV1)) {
        *pCount = 3u;
    } else {
        *pCount = 4u;
    }
}

static VOID APIENTRY Video_GetDecoderBufferInfo(
    D3D10DDI_HDEVICE hDevice, const D3D11_1DDI_VIDEO_DECODER_DESC *pDesc,
    UINT Index, D3D11_1DDI_VIDEO_DECODER_BUFFER_INFO *pInfo)
{
    (void)hDevice;
    if (!pInfo)
        return;
    memset(pInfo, 0, sizeof(*pInfo));
    UINT w = (pDesc && pDesc->SampleWidth)  ? pDesc->SampleWidth  : 1920u;
    UINT h = (pDesc && pDesc->SampleHeight) ? pDesc->SampleHeight : 1080u;
    uint32_t codec = A740_IRIS_CODEC_H264;
    bool is_vp9_av1 = pDesc &&
        a740_d11_video_profile_to_codec(&pDesc->Guid, &codec, NULL) &&
        (codec == A740_IRIS_CODEC_VP9 || codec == A740_IRIS_CODEC_AV1);
    if (is_vp9_av1) {
        switch (Index) {
            case 0:
                pInfo->Type = D3D11_1DDI_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS;
                pInfo->Size = 4096u;
                break;
            case 1:
                pInfo->Type = D3D11_1DDI_VIDEO_DECODER_BUFFER_SLICE_CONTROL;
                pInfo->Size = 65536u;
                break;
            default:
                pInfo->Type = D3D11_1DDI_VIDEO_DECODER_BUFFER_BITSTREAM;
                pInfo->Size = w * h * 2u;
                if (pInfo->Size < (2u * 1024u * 1024u))
                    pInfo->Size = 2u * 1024u * 1024u;
                break;
        }
    } else {
        switch (Index) {
            case 0:
                pInfo->Type = D3D11_1DDI_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS;
                pInfo->Size = 4096u;
                break;
            case 1:
                pInfo->Type = D3D11_1DDI_VIDEO_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX;
                pInfo->Size = 4096u;
                break;
            case 2:
                pInfo->Type = D3D11_1DDI_VIDEO_DECODER_BUFFER_SLICE_CONTROL;
                pInfo->Size = 65536u;
                break;
            default:
                pInfo->Type = D3D11_1DDI_VIDEO_DECODER_BUFFER_BITSTREAM;
                pInfo->Size = w * h * 2u;
                if (pInfo->Size < (2u * 1024u * 1024u))
                    pInfo->Size = 2u * 1024u * 1024u;
                break;
        }
    }
    pInfo->Usage = D3D10_DDI_USAGE_DYNAMIC;
}

static SIZE_T APIENTRY Video_CalcPrivateDecoderSize(
    D3D10DDI_HDEVICE hDevice, const D3D11_1DDIARG_CREATEVIDEODECODER *pCreate)
{
    (void)hDevice; (void)pCreate;
    return sizeof(A740VideoDecoder);
}

static HRESULT APIENTRY Video_CreateDecoder(
    D3D10DDI_HDEVICE hDevice, const D3D11_1DDIARG_CREATEVIDEODECODER *pCreate,
    D3D11_1DDI_HDECODE hDecode, D3D11_1DDI_HRTDECODE hRTDecode)
{
    (void)hRTDecode;
    A740D11Device *dev = cast_dev(hDevice);
    if (!pCreate || !hDecode.pDrvPrivate)
        return E_INVALIDARG;

    uint32_t codec = 0;
    if (!a740_video_decode_enabled() ||
        !a740_d11_video_profile_to_codec(&pCreate->Desc.Guid, &codec, NULL) ||
        !a740_d11_video_format_supported(&pCreate->Desc.Guid, (uint32_t)pCreate->Desc.OutputFormat)) {
        return E_INVALIDARG;
    }

    A740VideoDecoder *dec = static_cast<A740VideoDecoder *>(hDecode.pDrvPrivate);
    memset(dec, 0, sizeof(*dec));
    dec->desc      = pCreate->Desc;
    dec->config    = pCreate->Config;
    dec->codec     = codec;
    dec->is10Bit   = (pCreate->Desc.OutputFormat == DXGI_FORMAT_P010);
    dec->hDev      = INVALID_HANDLE_VALUE;
    dec->outHeight = (pCreate->Desc.SampleHeight + 31u) & ~31u;
    dec->outStride = a740_d11_iris_row_bytes(
        0u, pCreate->Desc.SampleWidth, dec->outHeight, 0u, dec->is10Bit);

    HANDLE hDev = a740_open_iris_device();
    if (hDev == INVALID_HANDLE_VALUE) {
        A740_ERR("d3d11video: \\\\.\\QcomIris open failed err=%lu", (unsigned long)GetLastError());
        return E_FAIL;
    }

    bool tryZc = a740_video_zc_enabled() && dev && dev->vk_dev != VK_NULL_HANDLE &&
                 dev->vk_CreateBuffer != NULL && dev->vk_DestroyBuffer != NULL &&
                 dev->vk_BindBufferMemory2 != NULL && dev->vk_GetBufferMemoryRequirements2 != NULL &&
                 dev->vk_GetMemoryWin32HandleKHR != NULL;

    WIN_IRIS_OPEN_REQ req = {};
    WIN_IRIS_OPEN_RESP resp = {};
    DWORD ret = 0;
    req.codec        = codec;
    req.coded_width  = pCreate->Desc.SampleWidth;
    req.coded_height = pCreate->Desc.SampleHeight;
    req.flags        = WIN_IRIS_OPEN_FLAG_DECODE_ORDER |
                       (tryZc ? WIN_IRIS_OPEN_FLAG_EXTERNAL_OUT_BUFS : 0u);
    if (!DeviceIoControl(hDev, IOCTL_IRIS_OPEN_SESSION, &req, sizeof(req),
                         &resp, sizeof(resp), &ret, NULL) ||
        resp.status != 0 || resp.session_handle == 0u) {
        A740_ERR("d3d11video: IOCTL_IRIS_OPEN_SESSION failed st=%d", resp.status);
        CloseHandle(hDev);
        return E_FAIL;
    }

    dec->hDev          = hDev;
    dec->sessionHandle = resp.session_handle;
    dec->zcEnabled     = tryZc;
    if (resp.output_height) dec->outHeight = resp.output_height;
    if (resp.output_width) {
        dec->outStride = a740_d11_iris_row_bytes(
            resp.output_width, pCreate->Desc.SampleWidth,
            dec->outHeight, resp.output_size, dec->is10Bit);
    }
    A740_INFO("d3d11video: Iris HW session=%u codec=%u %ux%u (stride=%uB h=%u 10bit=%d dec_order=1 zc=%d)",
              dec->sessionHandle, codec, pCreate->Desc.SampleWidth, pCreate->Desc.SampleHeight,
              dec->outStride, dec->outHeight, (int)dec->is10Bit, (int)dec->zcEnabled);
    return S_OK;
}

static void a740_video_pending_clear_slot(A740PendingDpbSlot *s) {
    if (!s)
        return;
    if (s->pResource)
        s->pResource->Release();
    memset(s, 0, sizeof(*s));
}

static void a740_video_pending_record(
    A740VideoDecoder *dec, uint64_t tag, const A740VideoDecoderOutputView *view)
{
    if (!dec || tag == 0u)
        return;
    A740PendingDpbSlot *slot = &dec->pending[tag & (A740_VIDEO_PENDING_SLOTS - 1u)];
    a740_video_pending_clear_slot(slot);
    if (!view || !view->pRes || !view->pRes->base.pResource)
        return;
    view->pRes->base.pResource->AddRef();
    slot->tag             = tag;
    slot->pResource       = view->pRes->base.pResource;
    slot->width           = view->pRes->base.Width;
    slot->height          = view->pRes->base.Height;
    slot->format          = view->pRes->base.Format;
    slot->mipLevels       = view->pRes->base.MipLevels ? view->pRes->base.MipLevels : 1u;
    slot->mipSlice        = view->mipSlice;
    slot->firstArraySlice = view->firstArraySlice;
}

static bool a740_video_pending_take(
    A740VideoDecoder *dec, uint64_t tag, A740PendingDpbSlot *out)
{
    if (!dec || tag == 0u || !out)
        return false;
    A740PendingDpbSlot *slot = &dec->pending[tag & (A740_VIDEO_PENDING_SLOTS - 1u)];
    if (slot->tag != tag || !slot->pResource)
        return false;
    *out = *slot;
    memset(slot, 0, sizeof(*slot));
    return true;
}

static int a740_video_find_wc_mem_type(A740D11Device *dev, uint32_t reqBits) {
    if (!dev || !dev->vk_GetPhysicalDeviceMemoryProperties2)
        return -1;
    VkPhysicalDeviceMemoryProperties2 props = {};
    props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
    dev->vk_GetPhysicalDeviceMemoryProperties2(dev->vk_phys, &props);
    /* Prefer DEVICE_LOCAL without HOST_CACHED (Turnip Type 0 = MSM_BO_WC, NC OSH -> zero cache flush!) */
    for (uint32_t i = 0; i < props.memoryProperties.memoryTypeCount; i++) {
        if (!(reqBits & (1u << i))) continue;
        VkMemoryPropertyFlags f = props.memoryProperties.memoryTypes[i].propertyFlags;
        if ((f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) && !(f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT))
            return (int)i;
    }
    for (uint32_t i = 0; i < props.memoryProperties.memoryTypeCount; i++) {
        if (reqBits & (1u << i))
            return (int)i;
    }
    return -1;
}

static void a740_video_zc_destroy_vk_slots(A740D11Device *dev, A740VideoZcSlot *slots, uint32_t count) {
    if (!dev || !slots) return;
    for (uint32_t i = 0; i < count && i < IRIS_ZC_MAX_BUFS; i++) {
        if (slots[i].dxvkBuf) {
            DXVK_ReleaseVideoBuffer(slots[i].dxvkBuf);
            slots[i].dxvkBuf = NULL;
        }
        if (slots[i].vkBuf != VK_NULL_HANDLE && dev->vk_DestroyBuffer) {
            dev->vk_DestroyBuffer(dev->vk_dev, slots[i].vkBuf, NULL);
            slots[i].vkBuf = VK_NULL_HANDLE;
        }
        if (slots[i].vkMem != VK_NULL_HANDLE && dev->vk_FreeMemory) {
            dev->vk_FreeMemory(dev->vk_dev, slots[i].vkMem, NULL);
            slots[i].vkMem = VK_NULL_HANDLE;
        }
        memset(&slots[i], 0, sizeof(slots[i]));
    }
}

static VOID APIENTRY Video_DestroyDecoder(D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HDECODE hDecode) {
    A740D11Device *dev = cast_dev(hDevice);
    A740VideoDecoder *dec = static_cast<A740VideoDecoder *>(hDecode.pDrvPrivate);
    if (!dec)
        return;
    /* 1. Wait for any in-flight GPU copies reading zero-copy buffers and drop DXVK wrappers */
    if (dev && dev->base.pCtx1) {
        for (uint32_t i = 0; i < dec->zcBufCount && i < IRIS_ZC_MAX_BUFS; i++) {
            if (dec->zcBufs[i].heldByGpu && dec->zcBufs[i].dxvkBuf) {
                DXVK_WaitVideoBuffer(dev->base.pCtx1, dec->zcBufs[i].dxvkBuf, dec->zcBufs[i].copySeq);
                dec->zcBufs[i].heldByGpu = false;
            }
            if (dec->zcBufs[i].dxvkBuf) {
                DXVK_ReleaseVideoBuffer(dec->zcBufs[i].dxvkBuf);
                dec->zcBufs[i].dxvkBuf = NULL;
            }
        }
    }
    for (uint32_t i = 0; i < A740_VIDEO_PENDING_SLOTS; i++)
        a740_video_pending_clear_slot(&dec->pending[i]);
    /* 2. Close Iris session FIRST so QcomIris unmaps Iris SMMU & unpins A740_BOs before vkFreeMemory */
    if (dec->hDev != INVALID_HANDLE_VALUE && dec->sessionHandle != 0u) {
        WIN_IRIS_CLOSE_REQ req = { dec->sessionHandle, 0u };
        DWORD ret = 0;
        DeviceIoControl(dec->hDev, IOCTL_IRIS_CLOSE_SESSION, &req, sizeof(req), NULL, 0, &ret, NULL);
        dec->sessionHandle = 0u;
    }
    if (dec->hDev != INVALID_HANDLE_VALUE) {
        CloseHandle(dec->hDev);
        dec->hDev = INVALID_HANDLE_VALUE;
    }
    /* 3. Now destroy underlying Turnip VkBuffer + VkDeviceMemory cleanly */
    if (dev && dec->zcBufCount > 0u) {
        a740_video_zc_destroy_vk_slots(dev, dec->zcBufs, dec->zcBufCount);
        dec->zcBufCount = 0u;
        dec->zcHwQueued = 0u;
    }
    free(dec->ppBuf);   dec->ppBuf   = NULL; dec->ppCap   = 0u; dec->ppLen = 0u;
    free(dec->qmBuf);   dec->qmBuf   = NULL; dec->qmCap   = 0u; dec->qmLen = 0u;
    free(dec->scBuf);   dec->scBuf   = NULL; dec->scCap   = 0u; dec->scLen = 0u;
    free(dec->bsBuf);   dec->bsBuf   = NULL; dec->bsCap   = 0u; dec->bsLen = 0u;
    free(dec->normBuf); dec->normBuf = NULL; dec->normCap = 0u;
    free(dec->ioBuf);   dec->ioBuf   = NULL; dec->ioCap   = 0u;
    free(dec->packBuf); dec->packBuf = NULL; dec->packCap = 0u;
}

static HRESULT APIENTRY Video_DecoderExtension(
    D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HDECODE hDecode,
    const D3D11_1DDIARG_VIDEODECODEREXTENSION *pExt)
{
    (void)hDevice; (void)hDecode; (void)pExt;
    return S_OK;
}

static bool a740_video_ensure_cap(uint8_t **buf, size_t *cap, size_t need) {
    if (*cap >= need)
        return true;
    uint8_t *nb = static_cast<uint8_t *>(realloc(*buf, need));
    if (!nb)
        return false;
    *buf = nb;
    *cap = need;
    return true;
}

static HRESULT APIENTRY Video_DecoderBeginFrame(
    D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HDECODE hDecode,
    const D3D11_1DDIARG_VIDEODECODERBEGINFRAME *pBegin)
{
    (void)hDevice;
    A740VideoDecoder *dec = static_cast<A740VideoDecoder *>(hDecode.pDrvPrivate);
    if (!dec || !pBegin)
        return E_INVALIDARG;
    dec->activeView = static_cast<A740VideoDecoderOutputView *>(pBegin->hOutputView.pDrvPrivate);
    dec->ppLen      = 0u;
    dec->qmLen      = 0u;
    dec->scLen      = 0u;
    dec->bsLen      = 0u;
    return S_OK;
}

static HRESULT a740_video_upload_resp(
    A740D11Device *dev, A740VideoDecoder *dec,
    const WIN_IRIS_DECODE_RESP *resp, const uint8_t *pixels)
{
    if (!dev || !dev->base.pCtx1 || !dec || !resp || !pixels ||
        resp->status != IRIS_DECODE_STATUS_OK || resp->out_bytes == 0u)
        return S_OK;

    A740PendingDpbSlot target = {};
    bool ownedRef = false;
    if (resp->timestamp_us != 0u) {
        if (!a740_video_pending_take(dec, resp->timestamp_us, &target)) {
            /* Never overwrite dec->activeView with a mismatched/stale frame tag. */
            return S_OK;
        }
        ownedRef = true;
    } else if (dec->activeView && dec->activeView->pRes && dec->activeView->pRes->base.pResource) {
        A740D11Resource *dstRes = dec->activeView->pRes;
        target.pResource       = dstRes->base.pResource;
        target.width           = dstRes->base.Width;
        target.height          = dstRes->base.Height;
        target.format          = dstRes->base.Format;
        target.mipLevels       = dstRes->base.MipLevels ? dstRes->base.MipLevels : 1u;
        target.mipSlice        = dec->activeView->mipSlice;
        target.firstArraySlice = dec->activeView->firstArraySlice;
    } else {
        return S_OK;
    }

    UINT subres     = D3D11CalcSubresource(target.mipSlice, target.firstArraySlice, target.mipLevels);
    uint32_t texW   = target.width;
    uint32_t texH   = target.height;
    uint32_t outH   = resp->out_height ? resp->out_height : dec->outHeight;
    bool is10       = (resp->bit_depth == 10u || target.format == DXGI_FORMAT_P010 || dec->is10Bit);
    uint32_t bppY   = is10 ? 2u : 1u;
    uint32_t stride = a740_d11_iris_row_bytes(
        resp->out_width ? resp->out_width : dec->outStride,
        texW, outH, resp->out_bytes, is10);
    if (resp->out_height) dec->outHeight = resp->out_height;
    if (stride)           dec->outStride = stride;

    HRESULT hr = S_OK;
    /* DXVK UpdateSubresource on multi-plane NV12/P010 expects plane 0 (texH rows)
     * immediately followed by plane 1 (texH/2 rows) with identical SrcRowPitch. */
    if (outH == texH && stride >= texW * bppY &&
        (size_t)stride * ((size_t)texH + (size_t)((texH + 1u) / 2u)) <= resp->out_bytes) {
        dev->base.pCtx1->UpdateSubresource(target.pResource, subres, NULL, pixels, stride, 0);
    } else {
        size_t packNeed = (size_t)texW * bppY * ((size_t)texH + (size_t)((texH + 1u) / 2u));
        if (!a740_video_ensure_cap(&dec->packBuf, &dec->packCap, packNeed)) {
            hr = E_OUTOFMEMORY;
        } else {
            uint32_t packPitch = 0;
            if (a740_d11_pack_planar_yuv(pixels, resp->out_bytes, stride, outH,
                                         texW, texH, is10, dec->packBuf, dec->packCap, &packPitch) > 0u) {
                dev->base.pCtx1->UpdateSubresource(target.pResource, subres, NULL, dec->packBuf, packPitch, 0);
            }
        }
    }

    if (ownedRef && target.pResource)
        target.pResource->Release();
    return hr;
}

static HRESULT a740_video_zc_alloc_and_attach(
    A740D11Device *dev, A740VideoDecoder *dec, uint32_t minCount, uint32_t reqSize)
{
    if (!dev || !dec || !dev->base.pDev1 || !dev->base.pCtx1 || reqSize == 0u)
        return E_INVALIDARG;

    uint32_t cnt = minCount + 3u;
    if (cnt < 6u) cnt = 6u;
    if (cnt > IRIS_ZC_MAX_BUFS) cnt = IRIS_ZC_MAX_BUFS;
    uint32_t alignedSize = (reqSize + 4095u) & ~4095u;

    /* Preserve any previous DRC ring's VkBuffer/VkDeviceMemory until QcomIris detaches them */
    A740VideoZcSlot oldSlots[IRIS_ZC_MAX_BUFS];
    uint32_t oldCount = dec->zcBufCount;
    memset(oldSlots, 0, sizeof(oldSlots));
    if (oldCount > 0u) {
        if (oldCount > IRIS_ZC_MAX_BUFS) oldCount = IRIS_ZC_MAX_BUFS;
        for (uint32_t i = 0; i < oldCount; i++) {
            if (dec->zcBufs[i].heldByGpu && dec->zcBufs[i].dxvkBuf) {
                DXVK_WaitVideoBuffer(dev->base.pCtx1, dec->zcBufs[i].dxvkBuf, dec->zcBufs[i].copySeq);
                dec->zcBufs[i].heldByGpu = false;
            }
            if (dec->zcBufs[i].dxvkBuf) {
                DXVK_ReleaseVideoBuffer(dec->zcBufs[i].dxvkBuf);
                dec->zcBufs[i].dxvkBuf = NULL;
            }
            oldSlots[i] = dec->zcBufs[i];
            memset(&dec->zcBufs[i], 0, sizeof(dec->zcBufs[i]));
        }
        dec->zcBufCount = 0u;
        dec->zcHwQueued = 0u;
    }

    A740VideoZcSlot newSlots[IRIS_ZC_MAX_BUFS];
    memset(newSlots, 0, sizeof(newSlots));
    WIN_IRIS_ATTACH_BUFS_REQ attachReq = {};
    WIN_IRIS_ATTACH_BUFS_RESP attachResp = {};
    attachReq.session_handle = dec->sessionHandle;
    attachReq.buf_count      = cnt;

    HRESULT hr = S_OK;
    for (uint32_t i = 0; i < cnt; i++) {
        VkExternalMemoryBufferCreateInfo extBuf = {};
        extBuf.sType       = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO;
        extBuf.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT;

        VkBufferCreateInfo bci = {};
        bci.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.pNext       = &extBuf;
        bci.size        = alignedSize;
        bci.usage       = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

        VkBuffer vkBuf = VK_NULL_HANDLE;
        VkResult vkr = dev->vk_CreateBuffer(dev->vk_dev, &bci, NULL, &vkBuf);
        if (vkr != VK_SUCCESS || vkBuf == VK_NULL_HANDLE) {
            hr = E_OUTOFMEMORY;
            break;
        }

        VkBufferMemoryRequirementsInfo2 reqInfo = {};
        reqInfo.sType  = VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2;
        reqInfo.buffer = vkBuf;
        VkMemoryRequirements2 memReq = {};
        memReq.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2;
        dev->vk_GetBufferMemoryRequirements2(dev->vk_dev, &reqInfo, &memReq);

        int memIdx = a740_video_find_wc_mem_type(dev, memReq.memoryRequirements.memoryTypeBits);
        if (memIdx < 0) {
            dev->vk_DestroyBuffer(dev->vk_dev, vkBuf, NULL);
            hr = E_OUTOFMEMORY;
            break;
        }

        VkDeviceSize allocBytes = memReq.memoryRequirements.size;
        if (allocBytes < alignedSize) allocBytes = alignedSize;
        allocBytes = (allocBytes + 4095u) & ~4095u;

        VkMemoryDedicatedAllocateInfo dedicated = {};
        dedicated.sType  = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        dedicated.buffer = vkBuf;

        VkExportMemoryAllocateInfo exportInfo = {};
        exportInfo.sType       = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
        exportInfo.pNext       = &dedicated;
        exportInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT;

        VkMemoryAllocateInfo allocCi = {};
        allocCi.sType           = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocCi.pNext           = &exportInfo;
        allocCi.allocationSize  = allocBytes;
        allocCi.memoryTypeIndex = (uint32_t)memIdx;

        VkDeviceMemory vkMem = VK_NULL_HANDLE;
        vkr = dev->vk_AllocateMemory(dev->vk_dev, &allocCi, NULL, &vkMem);
        if (vkr != VK_SUCCESS || vkMem == VK_NULL_HANDLE) {
            dev->vk_DestroyBuffer(dev->vk_dev, vkBuf, NULL);
            hr = E_OUTOFMEMORY;
            break;
        }

        VkBindBufferMemoryInfo bindInfo = {};
        bindInfo.sType        = VK_STRUCTURE_TYPE_BIND_BUFFER_MEMORY_INFO;
        bindInfo.buffer       = vkBuf;
        bindInfo.memory       = vkMem;
        bindInfo.memoryOffset = 0u;
        vkr = dev->vk_BindBufferMemory2(dev->vk_dev, 1u, &bindInfo);
        if (vkr != VK_SUCCESS) {
            dev->vk_FreeMemory(dev->vk_dev, vkMem, NULL);
            dev->vk_DestroyBuffer(dev->vk_dev, vkBuf, NULL);
            hr = E_OUTOFMEMORY;
            break;
        }

        VkMemoryGetWin32HandleInfoKHR getH = {};
        getH.sType      = VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR;
        getH.memory     = vkMem;
        getH.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT;
        HANDLE rawH = NULL;
        vkr = dev->vk_GetMemoryWin32HandleKHR(dev->vk_dev, &getH, &rawH);
        if (vkr != VK_SUCCESS || rawH == NULL) {
            dev->vk_FreeMemory(dev->vk_dev, vkMem, NULL);
            dev->vk_DestroyBuffer(dev->vk_dev, vkBuf, NULL);
            hr = E_FAIL;
            break;
        }

        void *dxvkBuf = NULL;
        hr = DXVK_ImportVideoBuffer(dev->base.pDev1, vkBuf, alignedSize, &dxvkBuf);
        if (FAILED(hr) || !dxvkBuf) {
            dev->vk_FreeMemory(dev->vk_dev, vkMem, NULL);
            dev->vk_DestroyBuffer(dev->vk_dev, vkBuf, NULL);
            hr = FAILED(hr) ? hr : E_FAIL;
            break;
        }

        newSlots[i].vkBuf     = vkBuf;
        newSlots[i].vkMem     = vkMem;
        newSlots[i].gemHandle = (uint32_t)(uintptr_t)rawH;
        newSlots[i].size      = alignedSize;
        newSlots[i].dxvkBuf   = dxvkBuf;
        attachReq.gem_handles[i] = newSlots[i].gemHandle;
        attachReq.buf_sizes[i]   = alignedSize;
    }

    if (SUCCEEDED(hr)) {
        DWORD retBytes = 0;
        BOOL ok = DeviceIoControl(dec->hDev, IOCTL_IRIS_ATTACH_GPU_BUFS,
                                  &attachReq, sizeof(attachReq),
                                  &attachResp, sizeof(attachResp),
                                  &retBytes, NULL);
        if (!ok || retBytes < sizeof(attachResp) || attachResp.status != 0) {
            A740_WARN("d3d11video: IOCTL_IRIS_ATTACH_GPU_BUFS failed ok=%d st=%d err=%lu",
                      (int)ok, attachResp.status, (unsigned long)GetLastError());
            hr = E_FAIL;
        }
    }

    if (FAILED(hr)) {
        a740_video_zc_destroy_vk_slots(dev, newSlots, cnt);
        if (oldCount > 0u) {
            /* Keep old slots referenced if attach failed before KMD detached them */
            memcpy(dec->zcBufs, oldSlots, oldCount * sizeof(A740VideoZcSlot));
            dec->zcBufCount = oldCount;
        }
        return hr;
    }

    /* Old slots are now unmapped from Iris SMMU & unpinned in Adreno740-KMD -> safe to free */
    if (oldCount > 0u) {
        a740_video_zc_destroy_vk_slots(dev, oldSlots, oldCount);
    }

    memcpy(dec->zcBufs, newSlots, cnt * sizeof(A740VideoZcSlot));
    dec->zcBufCount = cnt;
    dec->zcHwQueued = cnt;
    if (attachResp.output_stride) dec->outStride = attachResp.output_stride;
    if (attachResp.output_height) dec->outHeight = attachResp.output_height;
    A740_INFO("d3d11video: ZERO-COPY attached %u GPU buffers (%u KiB each, stride=%u h=%u)",
              cnt, alignedSize / 1024u, dec->outStride, dec->outHeight);
    return S_OK;
}

static uint32_t a740_video_zc_collect_releases(
    A740D11Device *dev, A740VideoDecoder *dec, bool forceWaitOldest)
{
    if (!dev || !dev->base.pCtx1 || !dec || dec->zcBufCount == 0u)
        return 0u;

    uint32_t mask = 0u;
    for (uint32_t i = 0; i < dec->zcBufCount && i < IRIS_ZC_MAX_BUFS; i++) {
        if (dec->zcBufs[i].heldByGpu && dec->zcBufs[i].dxvkBuf) {
            if (!DXVK_IsVideoBufferInUse(dev->base.pCtx1, dec->zcBufs[i].dxvkBuf, dec->zcBufs[i].copySeq)) {
                dec->zcBufs[i].heldByGpu = false;
                mask |= (1u << i);
            }
        }
    }

    if (mask == 0u && forceWaitOldest) {
        uint32_t oldestIdx = IRIS_ZC_MAX_BUFS;
        uint64_t oldestSeq = UINT64_MAX;
        for (uint32_t i = 0; i < dec->zcBufCount && i < IRIS_ZC_MAX_BUFS; i++) {
            if (dec->zcBufs[i].heldByGpu && dec->zcBufs[i].dxvkBuf && dec->zcBufs[i].copySeq <= oldestSeq) {
                oldestSeq = dec->zcBufs[i].copySeq;
                oldestIdx = i;
            }
        }
        if (oldestIdx < dec->zcBufCount) {
            DXVK_WaitVideoBuffer(dev->base.pCtx1, dec->zcBufs[oldestIdx].dxvkBuf, dec->zcBufs[oldestIdx].copySeq);
            dec->zcBufs[oldestIdx].heldByGpu = false;
            mask |= (1u << oldestIdx);
            /* Reap any other buffers that also finished during that single flush/wait */
            for (uint32_t i = 0; i < dec->zcBufCount && i < IRIS_ZC_MAX_BUFS; i++) {
                if (dec->zcBufs[i].heldByGpu && dec->zcBufs[i].dxvkBuf) {
                    if (!DXVK_IsVideoBufferInUse(dev->base.pCtx1, dec->zcBufs[i].dxvkBuf, dec->zcBufs[i].copySeq)) {
                        dec->zcBufs[i].heldByGpu = false;
                        mask |= (1u << i);
                    }
                }
            }
        }
    }
    return mask;
}

static HRESULT a740_video_zc_submit_gpu_copy(
    A740D11Device *dev, A740VideoDecoder *dec, const WIN_IRIS_DECODE_ZC_RESP *resp)
{
    if (!dev || !dev->base.pCtx1 || !dec || !resp || resp->status != IRIS_DECODE_STATUS_OK)
        return S_OK;
    if (resp->buf_index >= dec->zcBufCount || !dec->zcBufs[resp->buf_index].dxvkBuf)
        return E_FAIL;

    A740PendingDpbSlot target = {};
    bool ownedRef = false;
    if (resp->timestamp_us != 0u) {
        if (!a740_video_pending_take(dec, resp->timestamp_us, &target)) {
            /* Stale tag: release buffer back to Iris on next call without copying */
            dec->zcBufs[resp->buf_index].heldByGpu = true;
            dec->zcBufs[resp->buf_index].copySeq   = 0u;
            return S_OK;
        }
        ownedRef = true;
    } else if (dec->activeView && dec->activeView->pRes && dec->activeView->pRes->base.pResource) {
        A740D11Resource *dstRes = dec->activeView->pRes;
        target.pResource       = dstRes->base.pResource;
        target.width           = dstRes->base.Width;
        target.height          = dstRes->base.Height;
        target.format          = dstRes->base.Format;
        target.mipLevels       = dstRes->base.MipLevels ? dstRes->base.MipLevels : 1u;
        target.mipSlice        = dec->activeView->mipSlice;
        target.firstArraySlice = dec->activeView->firstArraySlice;
    } else {
        dec->zcBufs[resp->buf_index].heldByGpu = true;
        dec->zcBufs[resp->buf_index].copySeq   = 0u;
        return S_OK;
    }

    uint32_t outH   = resp->out_height ? resp->out_height : dec->outHeight;
    bool is10       = (resp->bit_depth == 10u || target.format == DXGI_FORMAT_P010 || dec->is10Bit);
    uint32_t stride = a740_d11_iris_row_bytes(
        resp->out_width ? resp->out_width : dec->outStride,
        target.width, outH, dec->zcBufs[resp->buf_index].size, is10);
    if (resp->out_height) dec->outHeight = resp->out_height;
    if (stride)           dec->outStride = stride;

    uint64_t copySeq = 0u;
    HRESULT hr = DXVK_CopyVideoBufferToTexture2D(
        dev->base.pCtx1, target.pResource,
        target.mipSlice, target.firstArraySlice,
        dec->zcBufs[resp->buf_index].dxvkBuf,
        stride, outH, target.width, target.height, &copySeq);

    dec->zcBufs[resp->buf_index].heldByGpu = true;
    dec->zcBufs[resp->buf_index].copySeq   = SUCCEEDED(hr) ? copySeq : 0u;

    if (ownedRef && target.pResource)
        target.pResource->Release();
    return hr;
}

static HRESULT a740_video_execute_frame_zc(
    A740D11Device *dev, A740VideoDecoder *dec, size_t normLen)
{
    size_t inTotal = sizeof(WIN_IRIS_DECODE_ZC_REQ) + normLen;
    if (!a740_video_ensure_cap(&dec->ioBuf, &dec->ioCap, inTotal))
        return E_OUTOFMEMORY;

    uint64_t tag = ++dec->frameIdx;
    if (tag == 0u) tag = ++dec->frameIdx;
    a740_video_pending_record(dec, tag, dec->activeView);

    uint32_t relMask = a740_video_zc_collect_releases(
        dev, dec, (dec->zcBufCount > 0u && dec->zcHwQueued < 2u));

    WIN_IRIS_DECODE_ZC_REQ *req = reinterpret_cast<WIN_IRIS_DECODE_ZC_REQ *>(dec->ioBuf);
    memset(req, 0, sizeof(*req));
    req->session_handle   = dec->sessionHandle;
    req->flags            = 0u;
    req->timestamp_us     = tag;
    req->in_bytes         = (uint32_t)normLen;
    req->release_buf_mask = relMask;
    memcpy(dec->ioBuf + sizeof(WIN_IRIS_DECODE_ZC_REQ), dec->normBuf, normLen);

    WIN_IRIS_DECODE_ZC_RESP resp = {};
    DWORD retBytes = 0;
    BOOL ok = DeviceIoControl(dec->hDev, IOCTL_IRIS_DECODE_ZC,
                              dec->ioBuf, (DWORD)inTotal,
                              &resp, sizeof(resp),
                              &retBytes, NULL);
    if (!ok || retBytes < sizeof(resp))
        return E_FAIL;

    dec->zcHwQueued = resp.hw_queued_count;

    if (resp.status == IRIS_DECODE_STATUS_NEED_BUFS) {
        HRESULT hr = a740_video_zc_alloc_and_attach(dev, dec, resp.min_buf_count, resp.req_buf_size);
        if (FAILED(hr))
            return hr;

        /* Pull the decoded frame now that GPU output buffers are attached to Iris HW */
        WIN_IRIS_DECODE_ZC_REQ pullReq = {};
        pullReq.session_handle   = dec->sessionHandle;
        pullReq.flags            = 0u;
        pullReq.release_buf_mask = a740_video_zc_collect_releases(dev, dec, false);
        memset(&resp, 0, sizeof(resp));
        retBytes = 0;
        ok = DeviceIoControl(dec->hDev, IOCTL_IRIS_DECODE_ZC,
                             &pullReq, sizeof(pullReq),
                             &resp, sizeof(resp),
                             &retBytes, NULL);
        if (!ok || retBytes < sizeof(resp))
            return E_FAIL;
        dec->zcHwQueued = resp.hw_queued_count;
    }

    uint64_t lastOutTag = resp.timestamp_us;
    if (resp.status == IRIS_DECODE_STATUS_OK) {
        HRESULT hr = a740_video_zc_submit_gpu_copy(dev, dec, &resp);
        if (FAILED(hr))
            return hr;
    }

    /* Non-blocking drain of any additional primed ready frames (64B IOCTL, zero CPU copy) */
    for (UINT pull = 0u; pull < 4u && resp.status == IRIS_DECODE_STATUS_OK && lastOutTag != tag; pull++) {
        WIN_IRIS_DECODE_ZC_REQ pullReq = {};
        pullReq.session_handle   = dec->sessionHandle;
        pullReq.flags            = IRIS_DECODE_FLAG_NONBLOCK;
        pullReq.release_buf_mask = a740_video_zc_collect_releases(dev, dec, false);
        memset(&resp, 0, sizeof(resp));
        retBytes = 0;
        ok = DeviceIoControl(dec->hDev, IOCTL_IRIS_DECODE_ZC,
                             &pullReq, sizeof(pullReq),
                             &resp, sizeof(resp),
                             &retBytes, NULL);
        if (!ok || retBytes < sizeof(resp))
            break;
        dec->zcHwQueued = resp.hw_queued_count;
        if (resp.status == IRIS_DECODE_STATUS_NEED_BUFS) {
            (void)a740_video_zc_alloc_and_attach(dev, dec, resp.min_buf_count, resp.req_buf_size);
            break;
        }
        if (resp.status != IRIS_DECODE_STATUS_OK)
            break;
        lastOutTag = resp.timestamp_us;
        HRESULT hr = a740_video_zc_submit_gpu_copy(dev, dec, &resp);
        if (FAILED(hr))
            return hr;
    }
    return S_OK;
}

static HRESULT a740_video_execute_frame(A740D11Device *dev, A740VideoDecoder *dec) {
    if (!dev || !dev->base.pCtx1 || !dec || dec->bsLen == 0u)
        return S_OK;
    if (dec->hDev == INVALID_HANDLE_VALUE || dec->sessionHandle == 0u)
        return E_FAIL;

    const size_t numSlices = dec->scLen / sizeof(A740DxvaSliceShort);
    const A740DxvaSliceShort *slices =
        (numSlices > 0u && dec->scBuf)
            ? reinterpret_cast<const A740DxvaSliceShort *>(dec->scBuf)
            : NULL;

    size_t normNeed = dec->bsLen + 8192u + numSlices * 4u;
    if (!a740_video_ensure_cap(&dec->normBuf, &dec->normCap, normNeed))
        return E_OUTOFMEMORY;

    size_t normLen = 0u;
    switch (dec->codec) {
        case A740_IRIS_CODEC_H264: {
            const A740DxvaPicParamsH264 *pp =
                (dec->ppBuf && dec->ppLen >= sizeof(A740DxvaPicParamsH264))
                    ? reinterpret_cast<const A740DxvaPicParamsH264 *>(dec->ppBuf)
                    : NULL;
            const A740DxvaQmatrixH264 *qm =
                (dec->qmBuf && dec->qmLen >= sizeof(A740DxvaQmatrixH264))
                    ? reinterpret_cast<const A740DxvaQmatrixH264 *>(dec->qmBuf)
                    : NULL;
            if (pp) {
                normLen = a740_dxva_synth_h264(
                    pp, qm, slices, numSlices, dec->bsBuf, dec->bsLen,
                    dec->desc.SampleWidth, dec->desc.SampleHeight,
                    dec->normBuf, dec->normCap);
            } else {
                normLen = iris_normalize_bitstream(
                    dec->codec, dec->bsBuf, dec->bsLen, dec->normBuf, dec->normCap);
            }
            break;
        }
        case A740_IRIS_CODEC_HEVC: {
            const A740DxvaPicParamsHEVC *pp =
                (dec->ppBuf && dec->ppLen >= sizeof(A740DxvaPicParamsHEVC))
                    ? reinterpret_cast<const A740DxvaPicParamsHEVC *>(dec->ppBuf)
                    : NULL;
            const A740DxvaQmatrixHEVC *qm =
                (dec->qmBuf && dec->qmLen >= sizeof(A740DxvaQmatrixHEVC))
                    ? reinterpret_cast<const A740DxvaQmatrixHEVC *>(dec->qmBuf)
                    : NULL;
            if (pp) {
                normLen = a740_dxva_synth_hevc(
                    pp, qm, slices, numSlices, dec->bsBuf, dec->bsLen,
                    dec->desc.SampleWidth, dec->desc.SampleHeight,
                    dec->normBuf, dec->normCap);
            } else {
                normLen = iris_normalize_bitstream(
                    dec->codec, dec->bsBuf, dec->bsLen, dec->normBuf, dec->normCap);
            }
            break;
        }
        case A740_IRIS_CODEC_VP9:
            normLen = a740_dxva_synth_vp9(dec->bsBuf, dec->bsLen, dec->normBuf, dec->normCap);
            break;
        case A740_IRIS_CODEC_AV1: {
            const A740DxvaPicParamsAV1Head *pp =
                (dec->ppBuf && dec->ppLen >= sizeof(A740DxvaPicParamsAV1Head))
                    ? reinterpret_cast<const A740DxvaPicParamsAV1Head *>(dec->ppBuf)
                    : NULL;
            normLen = a740_dxva_synth_av1(pp, dec->bsBuf, dec->bsLen, dec->normBuf, dec->normCap);
            break;
        }
        default:
            normLen = iris_normalize_bitstream(
                dec->codec, dec->bsBuf, dec->bsLen, dec->normBuf, dec->normCap);
            break;
    }

    if (normLen == 0u)
        return S_OK;

    /* Standard Zero-Copy GPU DMA-BUF path (Adreno740 GEM BO <-> Iris SMMU -> GPU 2D BLT) */
    if (dec->zcEnabled) {
        HRESULT zcHr = a740_video_execute_frame_zc(dev, dec, normLen);
        if (SUCCEEDED(zcHr))
            return S_OK;
        /* Graceful fallback if running against an older QcomIris.sys/Adreno740.sys without ZC */
        if (dec->zcBufCount == 0u) {
            A740_WARN("d3d11video: zero-copy path failed hr=0x%08lx before attach, falling back to legacy IOCTL",
                      (unsigned long)zcHr);
            dec->zcEnabled = false;
            /* Re-open session without EXTERNAL_OUT_BUFS so QcomIris allocates internal output buffers */
            WIN_IRIS_CLOSE_REQ creq = { dec->sessionHandle, 0u };
            DWORD cret = 0;
            DeviceIoControl(dec->hDev, IOCTL_IRIS_CLOSE_SESSION, &creq, sizeof(creq), NULL, 0, &cret, NULL);
            WIN_IRIS_OPEN_REQ oreq = {};
            WIN_IRIS_OPEN_RESP oresp = {};
            oreq.codec        = dec->codec;
            oreq.coded_width  = dec->desc.SampleWidth;
            oreq.coded_height = dec->desc.SampleHeight;
            oreq.flags        = WIN_IRIS_OPEN_FLAG_DECODE_ORDER;
            if (!DeviceIoControl(dec->hDev, IOCTL_IRIS_OPEN_SESSION, &oreq, sizeof(oreq),
                                 &oresp, sizeof(oresp), &cret, NULL) ||
                oresp.status != 0 || oresp.session_handle == 0u) {
                dec->sessionHandle = 0u;
                return E_FAIL;
            }
            dec->sessionHandle = oresp.session_handle;
        } else {
            return zcHr;
        }
    }

    size_t inTotal      = sizeof(WIN_IRIS_DECODE_REQ) + normLen;
    size_t outPixelsCap = (size_t)dec->outStride * ((size_t)dec->outHeight + (size_t)((dec->outHeight + 1u) / 2u));
    if (outPixelsCap < (256u * 1024u))
        outPixelsCap = 256u * 1024u;
    size_t outTotal = sizeof(WIN_IRIS_DECODE_RESP) + outPixelsCap;
    size_t needIo   = inTotal > outTotal ? inTotal : outTotal;
    if (!a740_video_ensure_cap(&dec->ioBuf, &dec->ioCap, needIo))
        return E_OUTOFMEMORY;

    uint64_t tag = ++dec->frameIdx;
    if (tag == 0u) tag = ++dec->frameIdx;
    a740_video_pending_record(dec, tag, dec->activeView);

    WIN_IRIS_DECODE_REQ *req = reinterpret_cast<WIN_IRIS_DECODE_REQ *>(dec->ioBuf);
    memset(req, 0, sizeof(*req));
    req->session_handle = dec->sessionHandle;
    req->flags          = 0u;
    req->timestamp_us   = tag;
    req->in_bytes       = (uint32_t)normLen;
    memcpy(dec->ioBuf + sizeof(WIN_IRIS_DECODE_REQ), dec->normBuf, normLen);

    DWORD retBytes = 0;
    BOOL ok = DeviceIoControl(dec->hDev, IOCTL_IRIS_DECODE_FRAME,
                              dec->ioBuf, (DWORD)inTotal,
                              dec->ioBuf, (DWORD)outTotal,
                              &retBytes, NULL);
    if (!ok || retBytes < sizeof(WIN_IRIS_DECODE_RESP))
        return E_FAIL;

    const WIN_IRIS_DECODE_RESP *resp = reinterpret_cast<const WIN_IRIS_DECODE_RESP *>(dec->ioBuf);
    uint64_t lastOutTag = resp->timestamp_us;
    if (resp->status == IRIS_DECODE_STATUS_OK && resp->out_bytes > 0u) {
        HRESULT hr = a740_video_upload_resp(dev, dec, resp, dec->ioBuf + sizeof(WIN_IRIS_DECODE_RESP));
        if (FAILED(hr))
            return hr;
    }

    /* If an earlier primed frame came out first, immediately drain any remaining
     * ready frames (non-blocking) so the current decode-order tag lands in its
     * DPB slice before EndFrame returns. */
    for (UINT pull = 0u; pull < 4u && resp->status == IRIS_DECODE_STATUS_OK &&
         resp->out_bytes > 0u && lastOutTag != tag; pull++) {
        req = reinterpret_cast<WIN_IRIS_DECODE_REQ *>(dec->ioBuf);
        memset(req, 0, sizeof(*req));
        req->session_handle = dec->sessionHandle;
        req->flags          = IRIS_DECODE_FLAG_NONBLOCK;
        req->in_bytes       = 0u;
        retBytes            = 0;
        ok = DeviceIoControl(dec->hDev, IOCTL_IRIS_DECODE_FRAME,
                             dec->ioBuf, (DWORD)sizeof(WIN_IRIS_DECODE_REQ),
                             dec->ioBuf, (DWORD)outTotal,
                             &retBytes, NULL);
        if (!ok || retBytes < sizeof(WIN_IRIS_DECODE_RESP))
            break;
        resp = reinterpret_cast<const WIN_IRIS_DECODE_RESP *>(dec->ioBuf);
        lastOutTag = resp->timestamp_us;
        if (resp->status != IRIS_DECODE_STATUS_OK || resp->out_bytes == 0u)
            break;
        HRESULT hr = a740_video_upload_resp(dev, dec, resp, dec->ioBuf + sizeof(WIN_IRIS_DECODE_RESP));
        if (FAILED(hr))
            return hr;
    }
    return S_OK;
}

static VOID APIENTRY Video_DecoderEndFrame(D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HDECODE hDecode) {
    A740D11Device *dev    = cast_dev(hDevice);
    A740VideoDecoder *dec = static_cast<A740VideoDecoder *>(hDecode.pDrvPrivate);
    if (dev && dec) {
        if (dec->bsLen > 0u) {
            HRESULT hr = a740_video_execute_frame(dev, dec);
            if (FAILED(hr))
                tritonSetError(&dev->base, hr);
        }
        dec->activeView = NULL;
        dec->ppLen      = 0u;
        dec->qmLen      = 0u;
        dec->scLen      = 0u;
        dec->bsLen      = 0u;
    }
    if (dev && dev->base.pCtx1 && (!dec || !dec->zcEnabled))
        dev->base.pCtx1->Flush();
}

static HRESULT APIENTRY Video_DecoderSubmitBuffers(
    D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HDECODE hDecode,
    UINT BufferCount, const D3D11_1DDI_VIDEO_DECODER_BUFFER_DESC *pBuffers)
{
    A740D11Device *dev    = cast_dev(hDevice);
    A740VideoDecoder *dec = static_cast<A740VideoDecoder *>(hDecode.pDrvPrivate);
    if (!dev || !dev->base.pDev1 || !dev->base.pCtx1 || !dec || !pBuffers || BufferCount == 0u)
        return E_INVALIDARG;
    if (dec->hDev == INVALID_HANDLE_VALUE || dec->sessionHandle == 0u)
        return E_FAIL;

    const size_t baseBsOff = dec->bsLen;
    for (UINT i = 0; i < BufferCount; i++) {
        const D3D11_1DDI_VIDEO_DECODER_BUFFER_DESC *bd = &pBuffers[i];
        if (bd->DataSize == 0u)
            continue;
        A740D11Resource *res = cast_res(bd->hResource);
        if (!res || !res->base.pResource)
            continue;

        switch (bd->BufferType) {
            case D3D11_1DDI_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS: {
                if (!a740_video_ensure_cap(&dec->ppBuf, &dec->ppCap, bd->DataSize))
                    return E_OUTOFMEMORY;
                HRESULT hr = DXVK_ReadBufferBytes(
                    dev->base.pDev1, dev->base.pCtx1, res->base.pResource,
                    bd->DataOffset, bd->DataSize, dec->ppBuf);
                if (FAILED(hr))
                    return hr;
                dec->ppLen = bd->DataSize;
                break;
            }
            case D3D11_1DDI_VIDEO_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX: {
                if (!a740_video_ensure_cap(&dec->qmBuf, &dec->qmCap, bd->DataSize))
                    return E_OUTOFMEMORY;
                HRESULT hr = DXVK_ReadBufferBytes(
                    dev->base.pDev1, dev->base.pCtx1, res->base.pResource,
                    bd->DataOffset, bd->DataSize, dec->qmBuf);
                if (FAILED(hr))
                    return hr;
                dec->qmLen = bd->DataSize;
                break;
            }
            case D3D11_1DDI_VIDEO_DECODER_BUFFER_SLICE_CONTROL: {
                size_t prevScLen = dec->scLen;
                size_t need = prevScLen + bd->DataSize;
                if (!a740_video_ensure_cap(&dec->scBuf, &dec->scCap, need))
                    return E_OUTOFMEMORY;
                HRESULT hr = DXVK_ReadBufferBytes(
                    dev->base.pDev1, dev->base.pCtx1, res->base.pResource,
                    bd->DataOffset, bd->DataSize, dec->scBuf + prevScLen);
                if (FAILED(hr))
                    return hr;
                if (baseBsOff > 0u) {
                    size_t added = bd->DataSize / sizeof(A740DxvaSliceShort);
                    A740DxvaSliceShort *sc = reinterpret_cast<A740DxvaSliceShort *>(dec->scBuf + prevScLen);
                    for (size_t k = 0; k < added; k++)
                        sc[k].BSNALunitDataLocation += static_cast<uint32_t>(baseBsOff);
                }
                dec->scLen = need;
                break;
            }
            case D3D11_1DDI_VIDEO_DECODER_BUFFER_BITSTREAM: {
                size_t need = dec->bsLen + bd->DataSize;
                if (!a740_video_ensure_cap(&dec->bsBuf, &dec->bsCap, need))
                    return E_OUTOFMEMORY;
                HRESULT hr = DXVK_ReadBufferBytes(
                    dev->base.pDev1, dev->base.pCtx1, res->base.pResource,
                    bd->DataOffset, bd->DataSize, dec->bsBuf + dec->bsLen);
                if (FAILED(hr))
                    return hr;
                dec->bsLen = need;
                break;
            }
            default:
                break;
        }
    }
    return S_OK;
}

static SIZE_T APIENTRY Video_CalcPrivateDecoderOutputViewSize(
    D3D10DDI_HDEVICE hDevice, const D3D11_1DDIARG_CREATEVIDEODECODEROUTPUTVIEW *pCreate)
{
    (void)hDevice; (void)pCreate;
    return sizeof(A740VideoDecoderOutputView);
}

static HRESULT APIENTRY Video_CreateDecoderOutputView(
    D3D10DDI_HDEVICE hDevice, const D3D11_1DDIARG_CREATEVIDEODECODEROUTPUTVIEW *pCreate,
    D3D11_1DDI_HVIDEODECODEROUTPUTVIEW hView, D3D11_1DDI_HRTVIDEODECODEROUTPUTVIEW hRTView)
{
    (void)hDevice; (void)hRTView;
    if (!pCreate || !hView.pDrvPrivate)
        return E_INVALIDARG;
    A740VideoDecoderOutputView *v = static_cast<A740VideoDecoderOutputView *>(hView.pDrvPrivate);
    memset(v, 0, sizeof(*v));
    v->pRes            = cast_res(pCreate->hDrvResource);
    v->decodeProfile   = pCreate->DecodeProfile;
    v->mipSlice        = pCreate->MipSlice;
    v->firstArraySlice = pCreate->FirstArraySlice;
    v->arraySize       = pCreate->ArraySize ? pCreate->ArraySize : 1u;
    return S_OK;
}

static VOID APIENTRY Video_DestroyDecoderOutputView(
    D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HVIDEODECODEROUTPUTVIEW hView)
{
    (void)hDevice; (void)hView;
}

/* =========================================================================
 * GPU-Accelerated Video Processor DDI (delegated to DXVK ID3D11VideoDevice/Context)
 * ========================================================================= */

static SIZE_T APIENTRY VP_CalcPrivateEnumSize(
    D3D10DDI_HDEVICE hDevice, const D3D11_1DDIARG_CREATEVIDEOPROCESSORENUM *pCreate)
{
    (void)hDevice; (void)pCreate;
    return sizeof(A740VideoProcessorEnum);
}

static HRESULT APIENTRY VP_CreateEnum(
    D3D10DDI_HDEVICE hDevice, const D3D11_1DDIARG_CREATEVIDEOPROCESSORENUM *pCreate,
    D3D11_1DDI_HVIDEOPROCESSORENUM hEnum, D3D11_1DDI_HRTVIDEOPROCESSORENUM hRTEnum)
{
    (void)hRTEnum;
    A740D11Device *dev = cast_dev(hDevice);
    if (!pCreate || !hEnum.pDrvPrivate)
        return E_INVALIDARG;
    A740VideoProcessorEnum *e = static_cast<A740VideoProcessorEnum *>(hEnum.pDrvPrivate);
    memset(e, 0, sizeof(*e));
    e->desc = pCreate->Desc;

    if (dev && dev->pVideoDev) {
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC d = {};
        d.InputFrameFormat = static_cast<D3D11_VIDEO_FRAME_FORMAT>(pCreate->Desc.InputFrameFormat);
        d.InputFrameRate   = pCreate->Desc.InputFrameRate;
        d.InputWidth       = pCreate->Desc.InputWidth;
        d.InputHeight      = pCreate->Desc.InputHeight;
        d.OutputFrameRate  = pCreate->Desc.OutputFrameRate;
        d.OutputWidth      = pCreate->Desc.OutputWidth;
        d.OutputHeight     = pCreate->Desc.OutputHeight;
        d.Usage            = static_cast<D3D11_VIDEO_USAGE>(pCreate->Desc.Usage);
        HRESULT hr = dev->pVideoDev->CreateVideoProcessorEnumerator(&d, &e->dxvkEnum);
        if (FAILED(hr))
            return hr;
    }
    return S_OK;
}

static VOID APIENTRY VP_DestroyEnum(D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HVIDEOPROCESSORENUM hEnum) {
    (void)hDevice;
    A740VideoProcessorEnum *e = static_cast<A740VideoProcessorEnum *>(hEnum.pDrvPrivate);
    if (e && e->dxvkEnum) {
        e->dxvkEnum->Release();
        e->dxvkEnum = NULL;
    }
}

static VOID APIENTRY VP_CheckFormat(
    D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HVIDEOPROCESSORENUM hEnum, DXGI_FORMAT Format, UINT *pFlags)
{
    (void)hDevice; (void)hEnum;
    if (!pFlags)
        return;
    switch (Format) {
        case DXGI_FORMAT_NV12:
        case DXGI_FORMAT_P010:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            *pFlags = D3D11_1DDI_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT |
                      D3D11_1DDI_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT;
            break;
        default:
            *pFlags = 0;
            break;
    }
}

static VOID APIENTRY VP_GetCaps(
    D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HVIDEOPROCESSORENUM hEnum, D3D11_1DDI_VIDEO_PROCESSOR_CAPS *pCaps)
{
    (void)hDevice; (void)hEnum;
    if (!pCaps)
        return;
    memset(pCaps, 0, sizeof(*pCaps));
    pCaps->DeviceCaps = D3D11_1DDI_VIDEO_PROCESSOR_DEVICE_CAPS_RGB_RANGE_CONVERSION |
                        D3D11_1DDI_VIDEO_PROCESSOR_DEVICE_CAPS_YCbCr_MATRIX_CONVERSION |
                        D3D11_1DDI_VIDEO_PROCESSOR_DEVICE_CAPS_NOMINAL_RANGE;
    pCaps->FeatureCaps = D3D11_1DDI_VIDEO_PROCESSOR_FEATURE_CAPS_ALPHA_FILL |
                         D3D11_1DDI_VIDEO_PROCESSOR_FEATURE_CAPS_ROTATION;
    pCaps->RateConversionCapsCount = 1;
    pCaps->MaxInputStreams         = 4;
    pCaps->MaxStreamStates         = 4;
}

static VOID APIENTRY VP_GetRateConversionCaps(
    D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HVIDEOPROCESSORENUM hEnum,
    UINT RateConversionIndex, D3D11_1DDI_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS *pCaps)
{
    (void)hDevice; (void)hEnum; (void)RateConversionIndex;
    if (!pCaps)
        return;
    memset(pCaps, 0, sizeof(*pCaps));
    pCaps->ConversionCaps = D3D11_1DDI_VIDEO_PROCESSOR_CONVERSION_CAPS_DEINTERLACE_BOB;
}

static VOID APIENTRY VP_GetCustomRate(
    D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HVIDEOPROCESSORENUM hEnum,
    UINT RateConversionIndex, UINT CustomRateIndex, D3D11_1DDI_VIDEO_PROCESSOR_CUSTOM_RATE *pRate)
{
    (void)hDevice; (void)hEnum; (void)RateConversionIndex; (void)CustomRateIndex;
    if (pRate)
        memset(pRate, 0, sizeof(*pRate));
}

static VOID APIENTRY VP_GetFilterRange(
    D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HVIDEOPROCESSORENUM hEnum,
    D3D11_1DDI_VIDEO_PROCESSOR_FILTER Filter, D3D11_1DDI_VIDEO_PROCESSOR_FILTER_RANGE *pRange)
{
    (void)hDevice; (void)hEnum; (void)Filter;
    if (pRange) {
        pRange->Minimum    = 0;
        pRange->Maximum    = 0;
        pRange->Default    = 0;
        pRange->Multiplier = 1.0f;
    }
}

static SIZE_T APIENTRY VP_CalcPrivateSize(
    D3D10DDI_HDEVICE hDevice, const D3D11_1DDIARG_CREATEVIDEOPROCESSOR *pCreate)
{
    (void)hDevice; (void)pCreate;
    return sizeof(A740VideoProcessor);
}

static HRESULT APIENTRY VP_Create(
    D3D10DDI_HDEVICE hDevice, const D3D11_1DDIARG_CREATEVIDEOPROCESSOR *pCreate,
    D3D11_1DDI_HVIDEOPROCESSOR hVP, D3D11_1DDI_HRTVIDEOPROCESSOR hRTVP)
{
    (void)hRTVP;
    A740D11Device *dev = cast_dev(hDevice);
    if (!pCreate || !hVP.pDrvPrivate)
        return E_INVALIDARG;
    A740VideoProcessor *vp = static_cast<A740VideoProcessor *>(hVP.pDrvPrivate);
    memset(vp, 0, sizeof(*vp));
    A740VideoProcessorEnum *e = static_cast<A740VideoProcessorEnum *>(pCreate->hVideoProcessorEnum.pDrvPrivate);
    if (e) {
        vp->desc = e->desc;
        if (dev && dev->pVideoDev && e->dxvkEnum) {
            HRESULT hr = dev->pVideoDev->CreateVideoProcessor(
                e->dxvkEnum, pCreate->RateConversionCapsIndex, &vp->dxvkVP);
            if (FAILED(hr))
                return hr;
        }
    }
    return S_OK;
}

static VOID APIENTRY VP_Destroy(D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HVIDEOPROCESSOR hVP) {
    (void)hDevice;
    A740VideoProcessor *vp = static_cast<A740VideoProcessor *>(hVP.pDrvPrivate);
    if (vp && vp->dxvkVP) {
        vp->dxvkVP->Release();
        vp->dxvkVP = NULL;
    }
}

static VOID APIENTRY VP_SetOutputTargetRect(D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h, BOOL en, const RECT *r) {
    A740D11Device *dev = cast_dev(d);
    A740VideoProcessor *vp = static_cast<A740VideoProcessor *>(h.pDrvPrivate);
    if (dev && dev->pVideoCtx && vp && vp->dxvkVP)
        dev->pVideoCtx->VideoProcessorSetOutputTargetRect(vp->dxvkVP, en, r);
}

static VOID APIENTRY VP_SetOutputBgColor(D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h, BOOL y, const D3D11_1DDI_VIDEO_COLOR *c) {
    A740D11Device *dev = cast_dev(d);
    A740VideoProcessor *vp = static_cast<A740VideoProcessor *>(h.pDrvPrivate);
    if (dev && dev->pVideoCtx && vp && vp->dxvkVP && c) {
        D3D11_VIDEO_COLOR vc;
        memcpy(&vc, c, sizeof(vc));
        dev->pVideoCtx->VideoProcessorSetOutputBackgroundColor(vp->dxvkVP, y, &vc);
    }
}

static VOID APIENTRY VP_SetOutputColorSpace(D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h, const D3D11_1DDI_VIDEO_PROCESSOR_COLOR_SPACE *cs) {
    A740D11Device *dev = cast_dev(d);
    A740VideoProcessor *vp = static_cast<A740VideoProcessor *>(h.pDrvPrivate);
    if (dev && dev->pVideoCtx && vp && vp->dxvkVP && cs) {
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE vcs = {};
        vcs.Usage         = cs->Usage;
        vcs.RGB_Range     = cs->RGB_Range;
        vcs.YCbCr_Matrix  = cs->YCbCr_Matrix;
        vcs.YCbCr_xvYCC   = cs->YCbCr_xvYCC;
        vcs.Nominal_Range = cs->Nominal_Range;
        dev->pVideoCtx->VideoProcessorSetOutputColorSpace(vp->dxvkVP, &vcs);
    }
}

static VOID APIENTRY VP_SetOutputAlphaFillMode(D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h, D3D11_1DDI_VIDEO_PROCESSOR_ALPHA_FILL_MODE m, UINT idx) {
    A740D11Device *dev = cast_dev(d);
    A740VideoProcessor *vp = static_cast<A740VideoProcessor *>(h.pDrvPrivate);
    if (dev && dev->pVideoCtx && vp && vp->dxvkVP)
        dev->pVideoCtx->VideoProcessorSetOutputAlphaFillMode(vp->dxvkVP, static_cast<D3D11_VIDEO_PROCESSOR_ALPHA_FILL_MODE>(m), idx);
}

static VOID APIENTRY VP_SetOutputConstriction(D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h, BOOL en, SIZE sz) {
    A740D11Device *dev = cast_dev(d);
    A740VideoProcessor *vp = static_cast<A740VideoProcessor *>(h.pDrvPrivate);
    if (dev && dev->pVideoCtx && vp && vp->dxvkVP)
        dev->pVideoCtx->VideoProcessorSetOutputConstriction(vp->dxvkVP, en, sz);
}

static VOID APIENTRY VP_SetOutputStereoMode(D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h, BOOL en) {
    A740D11Device *dev = cast_dev(d);
    A740VideoProcessor *vp = static_cast<A740VideoProcessor *>(h.pDrvPrivate);
    if (dev && dev->pVideoCtx && vp && vp->dxvkVP)
        dev->pVideoCtx->VideoProcessorSetOutputStereoMode(vp->dxvkVP, en);
}

static HRESULT APIENTRY VP_SetOutputExt(D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h, const GUID *g, UINT sz, void *p) { (void)d;(void)h;(void)g;(void)sz;(void)p; return E_NOTIMPL; }
static HRESULT APIENTRY VP_GetOutputExt(D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h, const GUID *g, UINT sz, void *p) { (void)d;(void)h;(void)g;(void)sz;(void)p; return E_NOTIMPL; }

static VOID APIENTRY VP_SetStreamFrameFormat(D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h, UINT s, D3D11_1DDI_VIDEO_FRAME_FORMAT f) {
    A740D11Device *dev = cast_dev(d);
    A740VideoProcessor *vp = static_cast<A740VideoProcessor *>(h.pDrvPrivate);
    if (dev && dev->pVideoCtx && vp && vp->dxvkVP)
        dev->pVideoCtx->VideoProcessorSetStreamFrameFormat(vp->dxvkVP, s, static_cast<D3D11_VIDEO_FRAME_FORMAT>(f));
}

static VOID APIENTRY VP_SetStreamColorSpace(D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h, UINT s, const D3D11_1DDI_VIDEO_PROCESSOR_COLOR_SPACE *cs) {
    A740D11Device *dev = cast_dev(d);
    A740VideoProcessor *vp = static_cast<A740VideoProcessor *>(h.pDrvPrivate);
    if (dev && dev->pVideoCtx && vp && vp->dxvkVP && cs) {
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE vcs = {};
        vcs.Usage         = cs->Usage;
        vcs.RGB_Range     = cs->RGB_Range;
        vcs.YCbCr_Matrix  = cs->YCbCr_Matrix;
        vcs.YCbCr_xvYCC   = cs->YCbCr_xvYCC;
        vcs.Nominal_Range = cs->Nominal_Range;
        dev->pVideoCtx->VideoProcessorSetStreamColorSpace(vp->dxvkVP, s, &vcs);
    }
}

static VOID APIENTRY VP_SetStreamOutputRate(D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h, UINT s, D3D11_1DDI_VIDEO_PROCESSOR_OUTPUT_RATE r, BOOL rep, const DXGI_RATIONAL *cr) {
    A740D11Device *dev = cast_dev(d);
    A740VideoProcessor *vp = static_cast<A740VideoProcessor *>(h.pDrvPrivate);
    if (dev && dev->pVideoCtx && vp && vp->dxvkVP)
        dev->pVideoCtx->VideoProcessorSetStreamOutputRate(vp->dxvkVP, s, static_cast<D3D11_VIDEO_PROCESSOR_OUTPUT_RATE>(r), rep, cr);
}

static VOID APIENTRY VP_SetStreamSourceRect(D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h, UINT s, BOOL en, const RECT *r) {
    A740D11Device *dev = cast_dev(d);
    A740VideoProcessor *vp = static_cast<A740VideoProcessor *>(h.pDrvPrivate);
    if (dev && dev->pVideoCtx && vp && vp->dxvkVP)
        dev->pVideoCtx->VideoProcessorSetStreamSourceRect(vp->dxvkVP, s, en, r);
}

static VOID APIENTRY VP_SetStreamDestRect(D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h, UINT s, BOOL en, const RECT *r) {
    A740D11Device *dev = cast_dev(d);
    A740VideoProcessor *vp = static_cast<A740VideoProcessor *>(h.pDrvPrivate);
    if (dev && dev->pVideoCtx && vp && vp->dxvkVP)
        dev->pVideoCtx->VideoProcessorSetStreamDestRect(vp->dxvkVP, s, en, r);
}

static VOID APIENTRY VP_SetStreamAlpha(D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h, UINT s, BOOL en, FLOAT a) {
    A740D11Device *dev = cast_dev(d);
    A740VideoProcessor *vp = static_cast<A740VideoProcessor *>(h.pDrvPrivate);
    if (dev && dev->pVideoCtx && vp && vp->dxvkVP)
        dev->pVideoCtx->VideoProcessorSetStreamAlpha(vp->dxvkVP, s, en, a);
}

static VOID APIENTRY VP_SetStreamPalette(D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h, UINT s, UINT cnt, const UINT *e) {
    A740D11Device *dev = cast_dev(d);
    A740VideoProcessor *vp = static_cast<A740VideoProcessor *>(h.pDrvPrivate);
    if (dev && dev->pVideoCtx && vp && vp->dxvkVP)
        dev->pVideoCtx->VideoProcessorSetStreamPalette(vp->dxvkVP, s, cnt, e);
}

static VOID APIENTRY VP_SetStreamPAR(D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h, UINT s, BOOL en, const DXGI_RATIONAL *sr, const DXGI_RATIONAL *dr) {
    A740D11Device *dev = cast_dev(d);
    A740VideoProcessor *vp = static_cast<A740VideoProcessor *>(h.pDrvPrivate);
    if (dev && dev->pVideoCtx && vp && vp->dxvkVP)
        dev->pVideoCtx->VideoProcessorSetStreamPixelAspectRatio(vp->dxvkVP, s, en, sr, dr);
}

static VOID APIENTRY VP_SetStreamLumaKey(D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h, UINT s, BOOL en, FLOAT lo, FLOAT hi) {
    A740D11Device *dev = cast_dev(d);
    A740VideoProcessor *vp = static_cast<A740VideoProcessor *>(h.pDrvPrivate);
    if (dev && dev->pVideoCtx && vp && vp->dxvkVP)
        dev->pVideoCtx->VideoProcessorSetStreamLumaKey(vp->dxvkVP, s, en, lo, hi);
}

static VOID APIENTRY VP_SetStreamStereoFmt(D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h, UINT s, BOOL en, D3D11_1DDI_VIDEO_PROCESSOR_STEREO_FORMAT f, BOOL l, BOOL b, D3D11_1DDI_VIDEO_PROCESSOR_STEREO_FLIP_MODE fm, int o) {
    A740D11Device *dev = cast_dev(d);
    A740VideoProcessor *vp = static_cast<A740VideoProcessor *>(h.pDrvPrivate);
    if (dev && dev->pVideoCtx && vp && vp->dxvkVP)
        dev->pVideoCtx->VideoProcessorSetStreamStereoFormat(vp->dxvkVP, s, en, static_cast<D3D11_VIDEO_PROCESSOR_STEREO_FORMAT>(f), l, b, static_cast<D3D11_VIDEO_PROCESSOR_STEREO_FLIP_MODE>(fm), o);
}

static VOID APIENTRY VP_SetStreamAutoProc(D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h, UINT s, BOOL en) {
    A740D11Device *dev = cast_dev(d);
    A740VideoProcessor *vp = static_cast<A740VideoProcessor *>(h.pDrvPrivate);
    if (dev && dev->pVideoCtx && vp && vp->dxvkVP)
        dev->pVideoCtx->VideoProcessorSetStreamAutoProcessingMode(vp->dxvkVP, s, en);
}

static VOID APIENTRY VP_SetStreamFilter(D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h, UINT s, D3D11_1DDI_VIDEO_PROCESSOR_FILTER f, BOOL en, int lvl) {
    A740D11Device *dev = cast_dev(d);
    A740VideoProcessor *vp = static_cast<A740VideoProcessor *>(h.pDrvPrivate);
    if (dev && dev->pVideoCtx && vp && vp->dxvkVP)
        dev->pVideoCtx->VideoProcessorSetStreamFilter(vp->dxvkVP, s, static_cast<D3D11_VIDEO_PROCESSOR_FILTER>(f), en, lvl);
}

static HRESULT APIENTRY VP_SetStreamExt(D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h, UINT s, const GUID *g, UINT sz, void *p) { (void)d;(void)h;(void)s;(void)g;(void)sz;(void)p; return E_NOTIMPL; }
static HRESULT APIENTRY VP_GetStreamExt(D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h, UINT s, const GUID *g, UINT sz, void *p) { (void)d;(void)h;(void)s;(void)g;(void)sz;(void)p; return E_NOTIMPL; }

static VOID APIENTRY VP_SetStreamRotation(D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h, UINT s, BOOL en, D3D11_1DDI_VIDEO_PROCESSOR_ROTATION r) {
    A740D11Device *dev = cast_dev(d);
    A740VideoProcessor *vp = static_cast<A740VideoProcessor *>(h.pDrvPrivate);
    if (dev && dev->pVideoCtx && vp && vp->dxvkVP)
        dev->pVideoCtx->VideoProcessorSetStreamRotation(vp->dxvkVP, s, en, static_cast<D3D11_VIDEO_PROCESSOR_ROTATION>(r));
}

/* Rebind VideoProcessor views when DXGI RotateResourceIdentities swaps the
 * underlying DXVK ID3D11Resource* on a FLIP_SEQUENTIAL swapchain backbuffer.
 * Without this, cached VPOV/VPIV handles keep rendering to the initial VkImage
 * while rotated backbuffers stay frozen on stale frames (period-N flicker). */
static void a740_vp_ensure_output_view(A740D11Device *dev, A740VideoProcessorOutputView *v) {
    if (!dev || !dev->pVideoDev || !v || !v->pRes || !v->dxvkEnum)
        return;
    ID3D11Resource *curRes = v->pRes->base.pResource;
    if (!curRes || (v->dxvkView && v->boundResource == curRes))
        return;
    if (v->dxvkView) {
        v->dxvkView->Release();
        v->dxvkView = NULL;
    }
    v->boundResource = NULL;
    HRESULT hr = dev->pVideoDev->CreateVideoProcessorOutputView(curRes, v->dxvkEnum, &v->desc, &v->dxvkView);
    if (SUCCEEDED(hr) && v->dxvkView) {
        v->boundResource = curRes;
    } else {
        A740_ERR("d3d11video: rebind VPOV after rotate failed hr=0x%08lx res=%p",
                 (unsigned long)hr, (void *)curRes);
    }
}

static void a740_vp_ensure_input_view(A740D11Device *dev, A740VideoProcessorInputView *v) {
    if (!dev || !dev->pVideoDev || !v || !v->pRes || !v->dxvkEnum)
        return;
    ID3D11Resource *curRes = v->pRes->base.pResource;
    if (!curRes || (v->dxvkView && v->boundResource == curRes))
        return;
    if (v->dxvkView) {
        v->dxvkView->Release();
        v->dxvkView = NULL;
    }
    v->boundResource = NULL;
    HRESULT hr = dev->pVideoDev->CreateVideoProcessorInputView(curRes, v->dxvkEnum, &v->desc, &v->dxvkView);
    if (SUCCEEDED(hr) && v->dxvkView) {
        v->boundResource = curRes;
    } else {
        A740_ERR("d3d11video: rebind VPIV after rotate failed hr=0x%08lx res=%p",
                 (unsigned long)hr, (void *)curRes);
    }
}

static HRESULT APIENTRY VP_Blt(
    D3D10DDI_HDEVICE hDevice,
    D3D11_1DDI_HVIDEOPROCESSOR hVP,
    D3D11_1DDI_HVIDEOPROCESSOROUTPUTVIEW hOutputView,
    UINT OutputFrame,
    UINT StreamCount,
    const D3D11_1DDI_VIDEO_PROCESSOR_STREAM *pStreams)
{
    A740D11Device *dev                 = cast_dev(hDevice);
    A740VideoProcessor *vp             = static_cast<A740VideoProcessor *>(hVP.pDrvPrivate);
    A740VideoProcessorOutputView *outV = static_cast<A740VideoProcessorOutputView *>(hOutputView.pDrvPrivate);
    if (!dev || !vp || !outV || !pStreams || StreamCount == 0u)
        return E_INVALIDARG;

    a740_vp_ensure_output_view(dev, outV);

    if (!dev->pVideoCtx || !vp->dxvkVP || !outV->dxvkView)
        return E_FAIL;

    D3D11_VIDEO_PROCESSOR_STREAM stackStreams[8];
    D3D11_VIDEO_PROCESSOR_STREAM *streams = (StreamCount <= 8u)
        ? stackStreams
        : static_cast<D3D11_VIDEO_PROCESSOR_STREAM *>(calloc(StreamCount, sizeof(*streams)));
    if (!streams)
        return E_OUTOFMEMORY;

    for (UINT i = 0; i < StreamCount; i++) {
        memset(&streams[i], 0, sizeof(streams[i]));
        streams[i].Enable            = pStreams[i].Enable;
        streams[i].OutputIndex       = pStreams[i].OutputIndex;
        streams[i].InputFrameOrField = pStreams[i].InputFrameOrField;
        A740VideoProcessorInputView *inV =
            static_cast<A740VideoProcessorInputView *>(pStreams[i].hInputSurface.pDrvPrivate);
        if (inV)
            a740_vp_ensure_input_view(dev, inV);
        streams[i].pInputSurface = inV ? inV->dxvkView : NULL;
        if (!streams[i].pInputSurface)
            streams[i].Enable = FALSE;
    }

    HRESULT hr = dev->pVideoCtx->VideoProcessorBlt(vp->dxvkVP, outV->dxvkView, OutputFrame, StreamCount, streams);
    if (streams != stackStreams)
        free(streams);

    /* Shared video surfaces:
     * - KeyedMutex shared textures flush on IDXGIKeyedMutex::ReleaseSync() per D3D11 spec
     *   (avoid redundant double-flush per frame across multi-stream video workloads).
     * - Non-KeyedMutex shared textures (e.g. MF_SA_D3D11_SHARED_WITHOUT_MUTEX) issue an
     *   async DXVK CS flush without stalling the caller thread on SynchronizeCsThread +
     *   LockSubmissionQueue for every single 320p/1080p video frame. */
    if (SUCCEEDED(hr) && outV->pRes && outV->pRes->base.IsShared) {
        const bool hasKeyedMutex =
#ifdef D3D10_1_DDI_RESOURCE_MISC_SHARED_KEYEDMUTEX
            (outV->pRes->base.MiscFlags & D3D10_1_DDI_RESOURCE_MISC_SHARED_KEYEDMUTEX) != 0u;
#else
            false;
#endif
        if (!hasKeyedMutex && dev->base.pCtx1) {
            dev->base.pCtx1->Flush();
        }
    }
    return hr;
}

static SIZE_T APIENTRY VP_CalcPrivateInputViewSize(
    D3D10DDI_HDEVICE d, const D3D11_1DDIARG_CREATEVIDEOPROCESSORINPUTVIEW *p)
{
    (void)d; (void)p;
    return sizeof(A740VideoProcessorInputView);
}

static HRESULT APIENTRY VP_CreateInputView(
    D3D10DDI_HDEVICE hDevice, const D3D11_1DDIARG_CREATEVIDEOPROCESSORINPUTVIEW *p,
    D3D11_1DDI_HVIDEOPROCESSORINPUTVIEW h, D3D11_1DDI_HRTVIDEOPROCESSORINPUTVIEW rt)
{
    (void)rt;
    A740D11Device *dev = cast_dev(hDevice);
    if (!p || !h.pDrvPrivate)
        return E_INVALIDARG;
    A740VideoProcessorInputView *v = static_cast<A740VideoProcessorInputView *>(h.pDrvPrivate);
    memset(v, 0, sizeof(*v));
    v->pRes            = cast_res(p->hDrvResource);
    v->mipSlice        = p->MipSlice;
    v->firstArraySlice = p->FirstArraySlice;
    v->arraySize       = p->ArraySize ? p->ArraySize : 1u;

    A740VideoProcessorEnum *e = static_cast<A740VideoProcessorEnum *>(p->hDrvVideoProcessorEnum.pDrvPrivate);
    if (dev && dev->pVideoDev && v->pRes && v->pRes->base.pResource && e && e->dxvkEnum) {
        memset(&v->desc, 0, sizeof(v->desc));
        v->desc.FourCC               = p->FourCC;
        v->desc.ViewDimension        = D3D11_VPIV_DIMENSION_TEXTURE2D;
        v->desc.Texture2D.MipSlice   = p->MipSlice;
        v->desc.Texture2D.ArraySlice = p->FirstArraySlice;
        v->dxvkEnum                  = e->dxvkEnum;
        v->dxvkEnum->AddRef();
        HRESULT hr = dev->pVideoDev->CreateVideoProcessorInputView(v->pRes->base.pResource, v->dxvkEnum, &v->desc, &v->dxvkView);
        if (FAILED(hr) || !v->dxvkView) {
            v->dxvkEnum->Release();
            v->dxvkEnum = NULL;
            A740_ERR("d3d11video: DXVK CreateVideoProcessorInputView failed hr=0x%08lx fmt=%u %ux%u",
                     (unsigned long)hr, (unsigned)v->pRes->base.Format, v->pRes->base.Width, v->pRes->base.Height);
            return FAILED(hr) ? hr : E_FAIL;
        }
        v->boundResource = v->pRes->base.pResource;
    }
    return S_OK;
}

static VOID APIENTRY VP_DestroyInputView(D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSORINPUTVIEW h) {
    (void)d;
    A740VideoProcessorInputView *v = static_cast<A740VideoProcessorInputView *>(h.pDrvPrivate);
    if (!v)
        return;
    if (v->dxvkView) {
        v->dxvkView->Release();
        v->dxvkView = NULL;
    }
    if (v->dxvkEnum) {
        v->dxvkEnum->Release();
        v->dxvkEnum = NULL;
    }
    v->boundResource = NULL;
}

static SIZE_T APIENTRY VP_CalcPrivateOutputViewSize(
    D3D10DDI_HDEVICE d, const D3D11_1DDIARG_CREATEVIDEOPROCESSOROUTPUTVIEW *p)
{
    (void)d; (void)p;
    return sizeof(A740VideoProcessorOutputView);
}

static HRESULT APIENTRY VP_CreateOutputView(
    D3D10DDI_HDEVICE hDevice, const D3D11_1DDIARG_CREATEVIDEOPROCESSOROUTPUTVIEW *p,
    D3D11_1DDI_HVIDEOPROCESSOROUTPUTVIEW h, D3D11_1DDI_HRTVIDEOPROCESSOROUTPUTVIEW rt)
{
    (void)rt;
    A740D11Device *dev = cast_dev(hDevice);
    if (!p || !h.pDrvPrivate)
        return E_INVALIDARG;
    A740VideoProcessorOutputView *v = static_cast<A740VideoProcessorOutputView *>(h.pDrvPrivate);
    memset(v, 0, sizeof(*v));
    v->pRes            = cast_res(p->hDrvResource);
    v->mipSlice        = p->MipSlice;
    v->firstArraySlice = p->FirstArraySlice;
    v->arraySize       = p->ArraySize ? p->ArraySize : 1u;

    A740VideoProcessorEnum *e = static_cast<A740VideoProcessorEnum *>(p->hDrvVideoProcessorEnum.pDrvPrivate);
    if (dev && dev->pVideoDev && v->pRes && v->pRes->base.pResource && e && e->dxvkEnum) {
        memset(&v->desc, 0, sizeof(v->desc));
        if (v->pRes->base.ArraySize > 1u || p->FirstArraySlice > 0u) {
            v->desc.ViewDimension                  = D3D11_VPOV_DIMENSION_TEXTURE2DARRAY;
            v->desc.Texture2DArray.MipSlice        = p->MipSlice;
            v->desc.Texture2DArray.FirstArraySlice = p->FirstArraySlice;
            v->desc.Texture2DArray.ArraySize       = v->arraySize;
        } else {
            v->desc.ViewDimension      = D3D11_VPOV_DIMENSION_TEXTURE2D;
            v->desc.Texture2D.MipSlice = p->MipSlice;
        }
        v->dxvkEnum = e->dxvkEnum;
        v->dxvkEnum->AddRef();
        HRESULT hr = dev->pVideoDev->CreateVideoProcessorOutputView(v->pRes->base.pResource, v->dxvkEnum, &v->desc, &v->dxvkView);
        if (FAILED(hr) || !v->dxvkView) {
            v->dxvkEnum->Release();
            v->dxvkEnum = NULL;
            A740_ERR("d3d11video: DXVK CreateVideoProcessorOutputView failed hr=0x%08lx fmt=%u %ux%u",
                     (unsigned long)hr, (unsigned)v->pRes->base.Format, v->pRes->base.Width, v->pRes->base.Height);
            return FAILED(hr) ? hr : E_FAIL;
        }
        v->boundResource = v->pRes->base.pResource;
    }
    return S_OK;
}

static VOID APIENTRY VP_DestroyOutputView(D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOROUTPUTVIEW h) {
    (void)d;
    A740VideoProcessorOutputView *v = static_cast<A740VideoProcessorOutputView *>(h.pDrvPrivate);
    if (!v)
        return;
    if (v->dxvkView) {
        v->dxvkView->Release();
        v->dxvkView = NULL;
    }
    if (v->dxvkEnum) {
        v->dxvkEnum->Release();
        v->dxvkEnum = NULL;
    }
    v->boundResource = NULL;
}

static VOID APIENTRY VP_InputViewHazard(
    D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSORINPUTVIEW v, D3D10DDI_HRESOURCE r)
{
    (void)d; (void)v; (void)r;
}

/* =========================================================================
 * Content Protection / Crypto / Authenticated Channel (ALL non-NULL!)
 * ========================================================================= */
static HRESULT APIENTRY CP_GetCaps(D3D10DDI_HDEVICE d, const GUID *c, const GUID *p, D3D11_1DDI_VIDEO_CONTENT_PROTECTION_CAPS *caps)
{ (void)d;(void)c;(void)p; if (caps) memset(caps, 0, sizeof(*caps)); return S_OK; }
static HRESULT APIENTRY CP_GetKeyExType(D3D10DDI_HDEVICE d, const GUID *c, const GUID *p, UINT i, GUID *k)
{ (void)d;(void)c;(void)p;(void)i;(void)k; return E_NOTIMPL; }
static SIZE_T APIENTRY CP_CalcCryptoSize(D3D10DDI_HDEVICE d, const D3D11_1DDIARG_CREATECRYPTOSESSION *p) { (void)d;(void)p; return 16; }
static HRESULT APIENTRY CP_CreateCrypto(D3D10DDI_HDEVICE d, const D3D11_1DDIARG_CREATECRYPTOSESSION *p, D3D11_1DDI_HCRYPTOSESSION h, D3D11_1DDI_HRTCRYPTOSESSION rt) { (void)d;(void)p;(void)h;(void)rt; return E_NOTIMPL; }
static VOID APIENTRY CP_DestroyCrypto(D3D10DDI_HDEVICE d, D3D11_1DDI_HCRYPTOSESSION h) { (void)d;(void)h; }
static VOID APIENTRY CP_GetCertSize(D3D10DDI_HDEVICE d, const D3D11_1DDI_CERTIFICATE_INFO *i, UINT *s) { (void)d;(void)i; if (s) *s = 0; }
static VOID APIENTRY CP_GetCert(D3D10DDI_HDEVICE d, const D3D11_1DDI_CERTIFICATE_INFO *i, UINT s, BYTE *b) { (void)d;(void)i;(void)s;(void)b; }
static HRESULT APIENTRY CP_NegCryptoKeyEx(D3D10DDI_HDEVICE d, D3D11_1DDI_HCRYPTOSESSION h, UINT s, BYTE *b) { (void)d;(void)h;(void)s;(void)b; return E_NOTIMPL; }
static VOID APIENTRY CP_EncBlt(D3D10DDI_HDEVICE d, D3D11_1DDI_HCRYPTOSESSION h, D3D10DDI_HRESOURCE s, D3D10DDI_HRESOURCE dst, UINT ivs, const VOID *iv) { (void)d;(void)h;(void)s;(void)dst;(void)ivs;(void)iv; }
static VOID APIENTRY CP_DecBlt(D3D10DDI_HDEVICE d, D3D11_1DDI_HCRYPTOSESSION h, D3D10DDI_HRESOURCE s, D3D10DDI_HRESOURCE dst, const D3D11_1DDI_ENCRYPTED_BLOCK_INFO *bi, UINT cks, const VOID *ck, UINT ivs, const VOID *iv) { (void)d;(void)h;(void)s;(void)dst;(void)bi;(void)cks;(void)ck;(void)ivs;(void)iv; }
static VOID APIENTRY CP_StartKeyRef(D3D10DDI_HDEVICE d, D3D11_1DDI_HCRYPTOSESSION h, UINT sz, VOID *r) { (void)d;(void)h;(void)sz;(void)r; }
static VOID APIENTRY CP_FinishKeyRef(D3D10DDI_HDEVICE d, D3D11_1DDI_HCRYPTOSESSION h) { (void)d;(void)h; }
static VOID APIENTRY CP_GetEncBltKey(D3D10DDI_HDEVICE d, D3D11_1DDI_HCRYPTOSESSION h, UINT sz, VOID *k) { (void)d;(void)h;(void)sz;(void)k; }
static SIZE_T APIENTRY CP_CalcAuthSize(D3D10DDI_HDEVICE d, const D3D11_1DDIARG_CREATEAUTHENTICATEDCHANNEL *p) { (void)d;(void)p; return 16; }
static HRESULT APIENTRY CP_CreateAuth(D3D10DDI_HDEVICE d, D3D11_1DDIARG_CREATEAUTHENTICATEDCHANNEL *p, D3D11_1DDI_HAUTHCHANNEL h, D3D11_1DDI_HRTAUTHCHANNEL rt) { (void)d;(void)p;(void)h;(void)rt; return E_NOTIMPL; }
static VOID APIENTRY CP_DestroyAuth(D3D10DDI_HDEVICE d, D3D11_1DDI_HAUTHCHANNEL h) { (void)d;(void)h; }
static HRESULT APIENTRY CP_NegAuthKeyEx(D3D10DDI_HDEVICE d, D3D11_1DDI_HAUTHCHANNEL h, UINT s, VOID *p) { (void)d;(void)h;(void)s;(void)p; return E_NOTIMPL; }
static HRESULT APIENTRY CP_QueryAuth(D3D10DDI_HDEVICE d, D3D11_1DDI_HAUTHCHANNEL h, UINT is, const VOID *ip, UINT os, VOID *op) { (void)d;(void)h;(void)is;(void)ip;(void)os;(void)op; return E_NOTIMPL; }
static HRESULT APIENTRY CP_ConfigAuth(D3D10DDI_HDEVICE d, D3D11_1DDI_HAUTHCHANNEL h, UINT is, const VOID *ip, D3D11_1DDI_AUTHENTICATED_CONFIGURE_OUTPUT *op) { (void)d;(void)h;(void)is;(void)ip;(void)op; return E_NOTIMPL; }
static HRESULT APIENTRY CP_DecGetHandle(D3D10DDI_HDEVICE d, D3D11_1DDI_HDECODE h, HANDLE *out) {
    (void)d;
    A740VideoDecoder *dec = static_cast<A740VideoDecoder *>(h.pDrvPrivate);
    if (out) *out = dec ? dec->hDev : NULL;
    return S_OK;
}
static HRESULT APIENTRY CP_CryptoGetHandle(D3D10DDI_HDEVICE d, D3D11_1DDI_HCRYPTOSESSION h, HANDLE *out) { (void)d;(void)h; if (out) *out = NULL; return E_NOTIMPL; }
static VOID APIENTRY CP_GetCaptureHandle(D3D10DDI_HDEVICE d, D3D11_1DDI_GETCAPTUREHANDLEDATA *p)
{ (void)d; if (p) { p->hAllocation = 0; p->DataOffset = 0; p->DataSize = 0; } }

/* =========================================================================
 * WDDM 2.0 / 2.1 Video DDI Extensions (13 WDDM 2.0 + 2 WDDM 2.1 entries)
 * ========================================================================= */
static void a740_d3dddi_colorspace_to_vp_cs(
    D3DDDI_COLOR_SPACE_TYPE cs, D3D11_VIDEO_PROCESSOR_COLOR_SPACE *out)
{
    memset(out, 0, sizeof(*out));
    switch (cs) {
        case D3DDDI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P709:
        case D3DDDI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P2020:
        case D3DDDI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020:
        case D3DDDI_COLOR_SPACE_RGB_STUDIO_G24_NONE_P709:
        case D3DDDI_COLOR_SPACE_RGB_STUDIO_G24_NONE_P2020:
            out->RGB_Range     = 1; /* Studio 16-235 */
            out->YCbCr_Matrix  = 1; /* BT.709 */
            out->Nominal_Range = 1; /* 16-235 */
            break;
        case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601:
            out->YCbCr_Matrix  = 0; /* BT.601 */
            out->Nominal_Range = 1; /* 16-235 */
            break;
        case D3DDDI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601:
        case D3DDDI_COLOR_SPACE_YCBCR_FULL_G22_NONE_P709_X601:
            out->YCbCr_Matrix  = 0; /* BT.601 */
            out->Nominal_Range = 2; /* 0-255 */
            break;
        case D3DDDI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709:
        case D3DDDI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P2020:
        case D3DDDI_COLOR_SPACE_YCBCR_FULL_GHLG_TOPLEFT_P2020:
            out->YCbCr_Matrix  = 1; /* BT.709 */
            out->Nominal_Range = 2; /* 0-255 */
            break;
        case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709:
        case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P2020:
        case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020:
        case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G22_TOPLEFT_P2020:
        case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G2084_TOPLEFT_P2020:
        case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_GHLG_TOPLEFT_P2020:
        case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G24_LEFT_P709:
        case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G24_LEFT_P2020:
        case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G24_TOPLEFT_P2020:
            out->YCbCr_Matrix  = 1; /* BT.709 */
            out->Nominal_Range = 1; /* 16-235 */
            break;
        default:
            /* Full-range RGB (BT.709 / sRGB default) */
            out->RGB_Range     = 0; /* Full 0-255 */
            out->YCbCr_Matrix  = 1; /* BT.709 */
            out->Nominal_Range = 2; /* 0-255 */
            break;
    }
    /* Encode exact D3DDDI_COLOR_SPACE_TYPE (== DXGI_COLOR_SPACE_TYPE) in
     * Reserved[25:0] (magic 0xA740 in bits [25:10], cs in bits [9:0]) so
     * DXVK's VideoProcessor blit selects exact BT.601/709/2020 matrices,
     * 8/10-bit Studio/Full range, and PQ/HLG HDR->SDR or scRGB conversion. */
    out->Reserved = (0xA740u << 10) | (static_cast<UINT>(cs) & 0x3FFu);
}

static bool a740_cs_is_pq(D3DDDI_COLOR_SPACE_TYPE cs)
{
    switch (cs) {
        case D3DDDI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020:
        case D3DDDI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020:
        case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020:
        case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G2084_TOPLEFT_P2020:
            return true;
        default:
            return false;
    }
}

static bool a740_cs_is_hlg(D3DDDI_COLOR_SPACE_TYPE cs)
{
    switch (cs) {
        case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_GHLG_TOPLEFT_P2020:
        case D3DDDI_COLOR_SPACE_YCBCR_FULL_GHLG_TOPLEFT_P2020:
            return true;
        default:
            return false;
    }
}

static HRESULT APIENTRY CP20_GetDataForNewHardwareKey(
    D3D10DDI_HDEVICE d, D3D11_1DDI_HCRYPTOSESSION h, UINT sz, const void *in, UINT64 *out)
{
    (void)d; (void)h; (void)sz; (void)in;
    if (out) *out = 0;
    return E_NOTIMPL;
}

static void APIENTRY CP20_CheckCryptoSessionStatus(
    D3D10DDI_HDEVICE d, D3D11_1DDI_HCRYPTOSESSION h, D3DWDDM2_0DDI_CRYPTO_SESSION_STATUS *pStatus)
{
    (void)d; (void)h;
    if (pStatus) *pStatus = D3DWDDM2_0DDI_CRYPTO_SESSION_STATUS_OK;
}

static HRESULT APIENTRY Video20_DecoderSubmitBuffers1(
    D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HDECODE hDecode,
    UINT BufferCount, const D3DWDDM2_0DDI_VIDEO_DECODER_BUFFER_DESC1 *pBufferDesc)
{
    if (!pBufferDesc || BufferCount == 0u)
        return E_INVALIDARG;
    D3D11_1DDI_VIDEO_DECODER_BUFFER_DESC stackBufs[16];
    D3D11_1DDI_VIDEO_DECODER_BUFFER_DESC *bufs = (BufferCount <= 16u)
        ? stackBufs
        : static_cast<D3D11_1DDI_VIDEO_DECODER_BUFFER_DESC *>(calloc(BufferCount, sizeof(*bufs)));
    if (!bufs)
        return E_OUTOFMEMORY;
    for (UINT i = 0; i < BufferCount; i++) {
        memset(&bufs[i], 0, sizeof(bufs[i]));
        bufs[i].hResource  = pBufferDesc[i].hResource;
        bufs[i].BufferType = pBufferDesc[i].BufferType;
        bufs[i].DataOffset = pBufferDesc[i].DataOffset;
        bufs[i].DataSize   = pBufferDesc[i].DataSize;
        bufs[i].pIV        = pBufferDesc[i].pIV;
        bufs[i].IVSize     = pBufferDesc[i].IVSize;
    }
    HRESULT hr = Video_DecoderSubmitBuffers(hDevice, hDecode, BufferCount, bufs);
    if (bufs != stackBufs)
        free(bufs);
    return hr;
}

static VOID APIENTRY Video20_QueryVideoCapabilities(
    D3D10DDI_HDEVICE hDevice, D3DWDDM2_0DDI_VIDEO_CAPABILITY_QUERY QueryType,
    UINT DataSize, VOID *pData)
{
    (void)hDevice;
    if (!pData)
        return;
    switch (QueryType) {
        case D3DWDDM2_0DDI_VIDEO_CAPABILITY_QUERY_DECODER_CAPS: {
            if (DataSize < sizeof(D3DWDDM2_0DDI_VIDEO_CAPABILITY_DECODER_CAPS))
                return;
            auto *c = static_cast<D3DWDDM2_0DDI_VIDEO_CAPABILITY_DECODER_CAPS *>(pData);
            bool ok = a740_video_decode_enabled() &&
                      a740_d11_video_profile_to_codec(&c->DecodeProfile, NULL, NULL) &&
                      c->SampleWidth >= 64u && c->SampleHeight >= 64u &&
                      c->SampleWidth <= 4096u && c->SampleHeight <= 2304u &&
                      (c->pCryptoType == NULL || a740_d11_guid16_eq(c->pCryptoType, &kA740DxvaNoEncrypt));
            c->Caps = ok ? 0u : D3DWDDM2_0DDI_VIDEO_DECODER_CAP_UNSUPPORTED;
            break;
        }
        case D3DWDDM2_0DDI_VIDEO_CAPABILITY_QUERY_DECODER_DOWNSAMPLING: {
            if (DataSize < sizeof(D3DWDDM2_0DDI_VIDEO_CAPABILITY_DECODER_DOWNSAMPLING))
                return;
            auto *d = static_cast<D3DWDDM2_0DDI_VIDEO_CAPABILITY_DECODER_DOWNSAMPLING *>(pData);
            d->Supported = FALSE;
            d->RealTime  = FALSE;
            break;
        }
        case D3DWDDM2_0DDI_VIDEO_CAPABILITY_QUERY_RECOMMEND_DECODER_DOWNSAMPLING: {
            if (DataSize < sizeof(D3DWDDM2_0DDI_VIDEO_CAPABILITY_RECOMMEND_DECODER_DOWNSAMPLING))
                return;
            auto *d = static_cast<D3DWDDM2_0DDI_VIDEO_CAPABILITY_RECOMMEND_DECODER_DOWNSAMPLING *>(pData);
            if (d->pInputDesc && d->pOutputDesc)
                *d->pOutputDesc = *d->pInputDesc;
            d->OutputColorSpace = d->InputColorSpace;
            break;
        }
        case D3DWDDM2_0DDI_VIDEO_CAPABILITY_QUERY_DECODER_DOWNSAMPLE_OUTPUT_FORMAT: {
            if (DataSize < sizeof(D3DWDDM2_0DDI_VIDEO_CAPABILITY_DECODER_DOWNSAMPLE_OUTPUT_FORMAT))
                return;
            auto *d = static_cast<D3DWDDM2_0DDI_VIDEO_CAPABILITY_DECODER_DOWNSAMPLE_OUTPUT_FORMAT *>(pData);
            d->Supported = FALSE;
            break;
        }
        default:
            break;
    }
}

static VOID APIENTRY VP20_CheckFormatConversion(
    D3D10DDI_HDEVICE hDevice, D3D11_1DDI_HVIDEOPROCESSORENUM hEnum,
    D3DWDDM2_0DDI_CHECK_VIDEO_PROCESSOR_FORMAT_CONVERSION *pConv)
{
    if (!pConv)
        return;
    UINT inFlags = 0, outFlags = 0;
    VP_CheckFormat(hDevice, hEnum, pConv->InputFormat, &inFlags);
    VP_CheckFormat(hDevice, hEnum, pConv->OutputFormat, &outFlags);
    bool fmtOk = (inFlags & D3D11_1DDI_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) &&
                 (outFlags & D3D11_1DDI_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT);
    if (!fmtOk) {
        pConv->Supported = FALSE;
        return;
    }
    /* Reject unsupported SDR/other -> PQ or HLG output encoding (no PQ/HLG OETF);
     * HDR10 PQ / HLG -> SDR BT.709 (tone-mapped), HDR -> scRGB G10, HDR passthrough
     * (PQ->PQ / HLG->HLG), BT.2020 SDR -> BT.709 SDR, and SDR -> SDR are supported. */
    const bool inPQ   = a740_cs_is_pq(pConv->InputColorSpace);
    const bool outPQ  = a740_cs_is_pq(pConv->OutputColorSpace);
    const bool inHLG  = a740_cs_is_hlg(pConv->InputColorSpace);
    const bool outHLG = a740_cs_is_hlg(pConv->OutputColorSpace);
    if ((outPQ && !inPQ) || (outHLG && !inHLG)) {
        pConv->Supported = FALSE;
        return;
    }
    pConv->Supported = TRUE;
}

static HRESULT APIENTRY Video20_EnableDownsampling(
    D3D10DDI_HDEVICE d, D3D11_1DDI_HDECODE h, D3DDDI_COLOR_SPACE_TYPE ics,
    const D3D11_1DDI_VIDEO_DECODER_DESC *od, D3DDDI_COLOR_SPACE_TYPE ocs, UINT refs)
{
    (void)d; (void)h; (void)ics; (void)od; (void)ocs; (void)refs;
    return E_NOTIMPL;
}

static HRESULT APIENTRY Video20_UpdateDownsampling(
    D3D10DDI_HDEVICE d, D3D11_1DDI_HDECODE h,
    const D3D11_1DDI_VIDEO_DECODER_DESC *od, D3DDDI_COLOR_SPACE_TYPE ocs)
{
    (void)d; (void)h; (void)od; (void)ocs;
    return E_NOTIMPL;
}

static VOID APIENTRY VP20_SetStreamMirror(
    D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h, UINT s, BOOL en, BOOL fh, BOOL fv)
{
    (void)d; (void)h; (void)s; (void)en; (void)fh; (void)fv;
}

static VOID APIENTRY VP20_SetOutputColorSpace1(
    D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h, D3DDDI_COLOR_SPACE_TYPE cs)
{
    A740D11Device *dev = cast_dev(d);
    A740VideoProcessor *vp = static_cast<A740VideoProcessor *>(h.pDrvPrivate);
    if (dev && vp && vp->dxvkVP) {
        if (dev->pVideoCtx1) {
            dev->pVideoCtx1->VideoProcessorSetOutputColorSpace1(
                vp->dxvkVP, static_cast<DXGI_COLOR_SPACE_TYPE>(cs));
        } else if (dev->pVideoCtx) {
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE vcs;
            a740_d3dddi_colorspace_to_vp_cs(cs, &vcs);
            dev->pVideoCtx->VideoProcessorSetOutputColorSpace(vp->dxvkVP, &vcs);
        }
    }
}

static VOID APIENTRY VP20_SetStreamColorSpace1(
    D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h, UINT s, D3DDDI_COLOR_SPACE_TYPE cs)
{
    A740D11Device *dev = cast_dev(d);
    A740VideoProcessor *vp = static_cast<A740VideoProcessor *>(h.pDrvPrivate);
    if (dev && vp && vp->dxvkVP) {
        if (dev->pVideoCtx1) {
            dev->pVideoCtx1->VideoProcessorSetStreamColorSpace1(
                vp->dxvkVP, s, static_cast<DXGI_COLOR_SPACE_TYPE>(cs));
        } else if (dev->pVideoCtx) {
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE vcs;
            a740_d3dddi_colorspace_to_vp_cs(cs, &vcs);
            dev->pVideoCtx->VideoProcessorSetStreamColorSpace(vp->dxvkVP, s, &vcs);
        }
    }
}

static VOID APIENTRY VP20_SetOutputShaderUsage(
    D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h, BOOL en)
{
    (void)d; (void)h; (void)en;
}

static HRESULT APIENTRY VP20_GetBehaviorHints(
    D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h,
    UINT ow, UINT oh, DXGI_FORMAT ofmt, UINT sc,
    const D3DWDDM2_0DDI_VIDEO_PROCESSOR_STREAM_BEHAVIOR_HINT *ps, UINT *pHints)
{
    (void)d; (void)h; (void)ow; (void)oh; (void)ofmt; (void)sc; (void)ps;
    if (pHints) *pHints = 0;
    return S_OK;
}

static void APIENTRY CP20_GetCryptoSessionPrivateDataSize(
    D3D10DDI_HDEVICE d, const GUID *ct, const GUID *dp, const GUID *kx,
    UINT *pInSz, UINT *pOutSz)
{
    (void)d; (void)ct; (void)dp; (void)kx;
    if (pInSz)  *pInSz  = 0;
    if (pOutSz) *pOutSz = 0;
}

static VOID APIENTRY VP21_SetOutputHDRMetaData(
    D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h,
    D3DDDI_HDR_METADATA_TYPE t, UINT sz, const VOID *md)
{
    (void)d; (void)h; (void)t; (void)sz; (void)md;
}

static VOID APIENTRY VP21_SetStreamHDRMetaData(
    D3D10DDI_HDEVICE d, D3D11_1DDI_HVIDEOPROCESSOR h, UINT s,
    D3DDDI_HDR_METADATA_TYPE t, UINT sz, const VOID *md)
{
    (void)d; (void)h; (void)s; (void)t; (void)sz; (void)md;
}

/* =========================================================================
 * Populate ALL D3D11.1 / WDDM 2.0 / WDDM 2.1 Video Func Tables & RetrieveSubObject
 * ========================================================================= */
template <typename T>
static void a740_fill_video_base_funcs(T *v) {
    v->pfnGetVideoDecoderProfileCount = Video_GetDecoderProfileCount;
    v->pfnGetVideoDecoderProfile = Video_GetDecoderProfile;
    v->pfnCheckVideoDecoderFormat = Video_CheckDecoderFormat;
    v->pfnGetVideoDecoderConfigCount = Video_GetDecoderConfigCount;
    v->pfnGetVideoDecoderConfig = Video_GetDecoderConfig;
    v->pfnGetVideoDecoderBufferTypeCount = Video_GetDecoderBufferTypeCount;
    v->pfnGetVideoDecoderBufferInfo = Video_GetDecoderBufferInfo;
    v->pfnCalcPrivateVideoDecoderSize = Video_CalcPrivateDecoderSize;
    v->pfnCreateVideoDecoder = Video_CreateDecoder;
    v->pfnDestroyVideoDecoder = Video_DestroyDecoder;
    v->pfnVideoDecoderExtension = Video_DecoderExtension;
    v->pfnVideoDecoderBeginFrame = Video_DecoderBeginFrame;
    v->pfnVideoDecoderEndFrame = Video_DecoderEndFrame;
    v->pfnVideoDecoderSubmitBuffers = Video_DecoderSubmitBuffers;

    v->pfnCalcPrivateVideoProcessorEnumSize = VP_CalcPrivateEnumSize;
    v->pfnCreateVideoProcessorEnum = VP_CreateEnum;
    v->pfnDestroyVideoProcessorEnum = VP_DestroyEnum;
    v->pfnCheckVideoProcessorFormat = VP_CheckFormat;
    v->pfnGetVideoProcessorCaps = VP_GetCaps;
    v->pfnGetVideoProcessorRateConversionCaps = VP_GetRateConversionCaps;
    v->pfnGetVideoProcessorCustomRate = VP_GetCustomRate;
    v->pfnGetVideoProcessorFilterRange = VP_GetFilterRange;
    v->pfnCalcPrivateVideoProcessorSize = VP_CalcPrivateSize;
    v->pfnCreateVideoProcessor = VP_Create;
    v->pfnDestroyVideoProcessor = VP_Destroy;
    v->pfnVideoProcessorSetOutputTargetRect = VP_SetOutputTargetRect;
    v->pfnVideoProcessorSetOutputBackgroundColor = VP_SetOutputBgColor;
    v->pfnVideoProcessorSetOutputColorSpace = VP_SetOutputColorSpace;
    v->pfnVideoProcessorSetOutputAlphaFillMode = VP_SetOutputAlphaFillMode;
    v->pfnVideoProcessorSetOutputConstriction = VP_SetOutputConstriction;
    v->pfnVideoProcessorSetOutputStereoMode = VP_SetOutputStereoMode;
    v->pfnVideoProcessorSetOutputExtension = VP_SetOutputExt;
    v->pfnVideoProcessorGetOutputExtension = VP_GetOutputExt;
    v->pfnVideoProcessorSetStreamFrameFormat = VP_SetStreamFrameFormat;
    v->pfnVideoProcessorSetStreamColorSpace = VP_SetStreamColorSpace;
    v->pfnVideoProcessorSetStreamOutputRate = VP_SetStreamOutputRate;
    v->pfnVideoProcessorSetStreamSourceRect = VP_SetStreamSourceRect;
    v->pfnVideoProcessorSetStreamDestRect = VP_SetStreamDestRect;
    v->pfnVideoProcessorSetStreamAlpha = VP_SetStreamAlpha;
    v->pfnVideoProcessorSetStreamPalette = VP_SetStreamPalette;
    v->pfnVideoProcessorSetStreamPixelAspectRatio = VP_SetStreamPAR;
    v->pfnVideoProcessorSetStreamLumaKey = VP_SetStreamLumaKey;
    v->pfnVideoProcessorSetStreamStereoFormat = VP_SetStreamStereoFmt;
    v->pfnVideoProcessorSetStreamAutoProcessingMode = VP_SetStreamAutoProc;
    v->pfnVideoProcessorSetStreamFilter = VP_SetStreamFilter;
    v->pfnVideoProcessorSetStreamExtension = VP_SetStreamExt;
    v->pfnVideoProcessorGetStreamExtension = VP_GetStreamExt;
    v->pfnVideoProcessorBlt = VP_Blt;

    v->pfnCalcPrivateVideoDecoderOutputViewSize = Video_CalcPrivateDecoderOutputViewSize;
    v->pfnCreateVideoDecoderOutputView = Video_CreateDecoderOutputView;
    v->pfnDestroyVideoDecoderOutputView = Video_DestroyDecoderOutputView;
    v->pfnCalcPrivateVideoProcessorInputViewSize = VP_CalcPrivateInputViewSize;
    v->pfnCreateVideoProcessorInputView = VP_CreateInputView;
    v->pfnDestroyVideoProcessorInputView = VP_DestroyInputView;
    v->pfnCalcPrivateVideoProcessorOutputViewSize = VP_CalcPrivateOutputViewSize;
    v->pfnCreateVideoProcessorOutputView = VP_CreateOutputView;
    v->pfnDestroyVideoProcessorOutputView = VP_DestroyOutputView;
    v->pfnVideoProcessorInputViewReadAfterWriteHazard = VP_InputViewHazard;

    v->pfnGetContentProtectionCaps = CP_GetCaps;
    v->pfnGetCryptoKeyExchangeType = CP_GetKeyExType;
    v->pfnCalcPrivateCryptoSessionSize = CP_CalcCryptoSize;
    v->pfnCreateCryptoSession = CP_CreateCrypto;
    v->pfnDestroyCryptoSession = CP_DestroyCrypto;
    v->pfnGetCertificateSize = CP_GetCertSize;
    v->pfnGetCertificate = CP_GetCert;
    v->pfnNegotiateCryptoSessionKeyExchange = CP_NegCryptoKeyEx;
    v->pfnEncryptionBlt = CP_EncBlt;
    v->pfnDecryptionBlt = CP_DecBlt;
    v->pfnStartSessionKeyRefresh = CP_StartKeyRef;
    v->pfnFinishSessionKeyRefresh = CP_FinishKeyRef;
    v->pfnGetEncryptionBltKey = CP_GetEncBltKey;
    v->pfnCalcPrivateAuthenticatedChannelSize = CP_CalcAuthSize;
    v->pfnCreateAuthenticatedChannel = CP_CreateAuth;
    v->pfnDestroyAuthenticatedChannel = CP_DestroyAuth;
    v->pfnNegotiateAuthenticatedChannelKeyExchange = CP_NegAuthKeyEx;
    v->pfnQueryAuthenticatedChannel = CP_QueryAuth;
    v->pfnConfigureAuthenticatedChannel = CP_ConfigAuth;
    v->pfnVideoDecoderGetHandle = CP_DecGetHandle;
    v->pfnCryptoSessionGetHandle = CP_CryptoGetHandle;
    v->pfnVideoProcessorSetStreamRotation = VP_SetStreamRotation;
    v->pfnGetCaptureHandle = CP_GetCaptureHandle;
}

template <typename T>
static void a740_fill_video_wddm2_0_ext(T *v) {
    v->pfnGetDataForNewHardwareKey = CP20_GetDataForNewHardwareKey;
    v->pfnCheckCryptoSessionStatus = CP20_CheckCryptoSessionStatus;
    v->pfnVideoDecoderSubmitBuffers1 = Video20_DecoderSubmitBuffers1;
    v->pfnQueryVideoCapabilities = Video20_QueryVideoCapabilities;
    v->pfnCheckVideoProcessorFormatConversion = VP20_CheckFormatConversion;
    v->pfnVideoDecoderEnableDownsampling = Video20_EnableDownsampling;
    v->pfnVideoDecoderUpdateDownsampling = Video20_UpdateDownsampling;
    v->pfnVideoProcessorSetStreamMirror = VP20_SetStreamMirror;
    v->pfnVideoProcessorSetOutputColorSpace1 = VP20_SetOutputColorSpace1;
    v->pfnVideoProcessorSetStreamColorSpace1 = VP20_SetStreamColorSpace1;
    v->pfnVideoProcessorSetOutputShaderUsage = VP20_SetOutputShaderUsage;
    v->pfnVideoProcessorGetBehaviorHints = VP20_GetBehaviorHints;
    v->pfnGetCryptoSessionPrivateDataSize = CP20_GetCryptoSessionPrivateDataSize;
}

extern "C" HRESULT APIENTRY a740_d11_retrieve_sub_object(
    D3D10DDI_HDEVICE hDevice,
    UINT32 SubDeviceID,
    SIZE_T ParamSize,
    void *pParams,
    SIZE_T OutputParamSize,
    void *pOutputParamsBuffer)
{
    (void)hDevice; (void)OutputParamSize; (void)pOutputParamsBuffer;
    switch (SubDeviceID) {
        case D3D11_1DDI_VIDEO_FUNCTIONS: {
            if (!pParams || ParamSize < sizeof(D3D11_1DDI_VIDEO_INPUT))
                return E_INVALIDARG;
            const D3D11_1DDI_VIDEO_INPUT *in = static_cast<const D3D11_1DDI_VIDEO_INPUT *>(pParams);
            if (!in->p11VideoDeviceFuncs)
                return E_INVALIDARG;
            a740_fill_video_base_funcs(in->p11VideoDeviceFuncs);
            A740_INFO("d3d11video: RetrieveSubObject(11.1 VIDEO_FUNCTIONS, relocate=%d) -> S_OK", (int)in->Relocate);
            return S_OK;
        }
        case D3DWDDM2_0DDI_VIDEO_FUNCTIONS: {
            if (!pParams || ParamSize < sizeof(D3DWDDM2_0DDI_VIDEO_INPUT))
                return E_INVALIDARG;
            const D3DWDDM2_0DDI_VIDEO_INPUT *in = static_cast<const D3DWDDM2_0DDI_VIDEO_INPUT *>(pParams);
            if (!in->pWDDM2_0VideoDeviceFuncs)
                return E_INVALIDARG;
            a740_fill_video_base_funcs(in->pWDDM2_0VideoDeviceFuncs);
            a740_fill_video_wddm2_0_ext(in->pWDDM2_0VideoDeviceFuncs);
            A740_INFO("d3d11video: RetrieveSubObject(WDDM2.0 VIDEO_FUNCTIONS, relocate=%d) -> S_OK", (int)in->Relocate);
            return S_OK;
        }
        case D3DWDDM2_1DDI_VIDEO_FUNCTIONS: {
            if (!pParams || ParamSize < sizeof(D3DWDDM2_1DDI_VIDEO_INPUT))
                return E_INVALIDARG;
            const D3DWDDM2_1DDI_VIDEO_INPUT *in = static_cast<const D3DWDDM2_1DDI_VIDEO_INPUT *>(pParams);
            if (!in->pWDDM2_1VideoDeviceFuncs)
                return E_INVALIDARG;
            a740_fill_video_base_funcs(in->pWDDM2_1VideoDeviceFuncs);
            a740_fill_video_wddm2_0_ext(in->pWDDM2_1VideoDeviceFuncs);
            in->pWDDM2_1VideoDeviceFuncs->pfnVideoProcessorSetOutputHDRMetaData = VP21_SetOutputHDRMetaData;
            in->pWDDM2_1VideoDeviceFuncs->pfnVideoProcessorSetStreamHDRMetaData = VP21_SetStreamHDRMetaData;
            A740_INFO("d3d11video: RetrieveSubObject(WDDM2.1 VIDEO_FUNCTIONS, relocate=%d) -> S_OK", (int)in->Relocate);
            return S_OK;
        }
        default:
            return E_NOTIMPL;
    }
}
