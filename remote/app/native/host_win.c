// The controlled PC: captures the main screen, compresses it to
// H.265 or H.264 on the graphics chip (or to H.264 in software), and plays back mouse
// and keyboard input.
//
// All hs_* calls belong to one thread; in_* calls may come from another one.
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3d10.h>
#include <dxgi1_2.h>
#include <strmif.h>
#include <mmsystem.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <codecapi.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define NAL_SPS 7       // stream settings in H.264
#define NAL_VPS 32      // and in H.265
#define CHANGED (-2)   // the encoder settled its format; ask it again

#define DROP(p) do { if (p) { IUnknown_Release((IUnknown *)(p)); (p) = NULL; } } while (0)

static struct {
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    IDXGIOutputDuplication *dup;
    ID3D11Texture2D *shot;        // last desktop picture, kept for repeats
    ID3D11Texture2D *nv12;        // input for the encoder
    ID3D11Texture2D *readback;    // software encoder only
    ID3D11VideoDevice *vdev;
    ID3D11VideoContext *vctx;
    ID3D11VideoProcessorEnumerator *vpe;
    ID3D11VideoProcessor *vp;
    ID3D11VideoProcessorInputView *in_view;
    ID3D11VideoProcessorOutputView *out_view;
    IMFDXGIDeviceManager *mgr;
    IMFTransform *enc;
    IMFMediaEventGenerator *events;
    ICodecAPI *codec;
    uint8_t header[256];
    UINT32 header_len;
    uint32_t src_w, src_h, w, h, fps;
    uint32_t made_us;             // time spent on the last picture
    int async, hardware, hevc, mf, need_input, have_output, com, want_key, timer, awake;
    int64_t frame_no;
} S;

// ---- the desktop that is on screen (sign-in, UAC or normal) ----------------

static __declspec(thread) HDESK t_desk;

// Follows Windows to the sign-in or UAC screen. Needs the SYSTEM account to get
// there; as a normal user it simply stays on the normal desktop.
static int follow_desktop(void) {
    HDESK now = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!now) return 0;
    wchar_t a[64] = {0}, b[64] = {0};
    DWORD n;
    GetUserObjectInformationW(now, UOI_NAME, a, sizeof a, &n);
    GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, b, sizeof b, &n);
    if (wcscmp(a, b) == 0 || !SetThreadDesktop(now)) {
        CloseDesktop(now);
        return 0;
    }
    if (t_desk) CloseDesktop(t_desk);
    t_desk = now;
    return 1;
}

// ---- encoder ---------------------------------------------------------------

static void set_u32(const GUID *key, ULONG value) {
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_UI4;
    v.ulVal = value;
    if (S.codec) ICodecAPI_SetValue(S.codec, key, &v);
}

static void close_encoder(void) {
    if (S.enc) IMFTransform_ProcessMessage(S.enc, MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
    DROP(S.events);
    DROP(S.codec);
    DROP(S.enc);
    DROP(S.readback);
    S.async = S.hardware = S.need_input = S.have_output = 0;
    S.header_len = 0;
}

static HRESULT video_type(IMFMediaType **out, const GUID *sub, uint32_t bitrate) {
    IMFMediaType *t = NULL;
    HRESULT hr = MFCreateMediaType(&t);
    if (FAILED(hr)) return hr;
    IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, sub);
    IMFMediaType_SetUINT32(t, &MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    IMFMediaType_SetUINT64(t, &MF_MT_FRAME_SIZE, ((UINT64)S.w << 32) | S.h);
    IMFMediaType_SetUINT64(t, &MF_MT_FRAME_RATE, ((UINT64)S.fps << 32) | 1u);
    IMFMediaType_SetUINT64(t, &MF_MT_PIXEL_ASPECT_RATIO, (1ull << 32) | 1u);
    IMFMediaType_SetUINT32(t, &MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    IMFMediaType_SetUINT32(t, &MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    if (bitrate) {
        IMFMediaType_SetUINT32(t, &MF_MT_AVG_BITRATE, bitrate);
        IMFMediaType_SetUINT32(t, &MF_MT_MPEG2_PROFILE, S.hevc ? (UINT32)eAVEncH265VProfile_Main_420_8 : (UINT32)eAVEncH264VProfile_Main);
    }
    *out = t;
    return S_OK;
}

static int start_encoder(IMFActivate *act, int hardware, uint32_t bitrate) {
    IMFAttributes *attr = NULL;
    IMFMediaType *type = NULL;
    HRESULT hr = IMFActivate_ActivateObject(act, &IID_IMFTransform, (void **)&S.enc);
    if (FAILED(hr)) return 0;
    S.hardware = hardware;
    UINT32 is_async = 0;
    if (SUCCEEDED(IMFTransform_GetAttributes(S.enc, &attr)) && attr) {
        IMFAttributes_GetUINT32(attr, &MF_TRANSFORM_ASYNC, &is_async);
        if (is_async) IMFAttributes_SetUINT32(attr, &MF_TRANSFORM_ASYNC_UNLOCK, 1);
        IMFAttributes_SetUINT32(attr, &MF_LOW_LATENCY, 1);
        IMFAttributes_Release(attr);
    }
    S.async = (int)is_async;
    if (hardware) {
        hr = IMFTransform_ProcessMessage(S.enc, MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)S.mgr);
        if (FAILED(hr)) goto fail;
    }
    IMFTransform_QueryInterface(S.enc, &IID_ICodecAPI, (void **)&S.codec);
    if (S.codec) {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_BOOL;
        v.boolVal = VARIANT_TRUE;
        ICodecAPI_SetValue(S.codec, &CODECAPI_AVLowLatencyMode, &v);
    }
    set_u32(&CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR);
    set_u32(&CODECAPI_AVEncCommonMeanBitRate, bitrate);
    set_u32(&CODECAPI_AVEncMPVDefaultBPictureCount, 0);
    // Key frames are sent on request, so a long gap here costs nothing.
    set_u32(&CODECAPI_AVEncMPVGOPSize, S.fps * 60u);

    if (FAILED(video_type(&type, S.hevc ? &MFVideoFormat_HEVC : &MFVideoFormat_H264, bitrate))) goto fail;
    hr = IMFTransform_SetOutputType(S.enc, 0, type, 0);
    IMFMediaType_Release(type);
    type = NULL;
    if (FAILED(hr)) goto fail;
    if (FAILED(video_type(&type, &MFVideoFormat_NV12, 0))) goto fail;
    hr = IMFTransform_SetInputType(S.enc, 0, type, 0);
    IMFMediaType_Release(type);
    type = NULL;
    if (FAILED(hr)) goto fail;

    if (SUCCEEDED(IMFTransform_GetOutputCurrentType(S.enc, 0, &type)) && type) {
        if (FAILED(IMFMediaType_GetBlob(type, &MF_MT_MPEG_SEQUENCE_HEADER, S.header, sizeof S.header, &S.header_len))) S.header_len = 0;
        IMFMediaType_Release(type);
    }
    if (S.async && FAILED(IMFTransform_QueryInterface(S.enc, &IID_IMFMediaEventGenerator, (void **)&S.events))) goto fail;
    if (!hardware) {
        D3D11_TEXTURE2D_DESC d;
        ID3D11Texture2D_GetDesc(S.nv12, &d);
        d.Usage = D3D11_USAGE_STAGING;
        d.BindFlags = 0;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(ID3D11Device_CreateTexture2D(S.dev, &d, NULL, &S.readback))) goto fail;
    }
    IMFTransform_ProcessMessage(S.enc, MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    IMFTransform_ProcessMessage(S.enc, MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    return 1;
fail:
    close_encoder();
    return 0;
}

// Collects what an asynchronous encoder reports, waiting until `want` is set.
static int pump(int *want, DWORD wait_ms) {
    ULONGLONG end = GetTickCount64() + wait_ms;
    for (;;) {
        IMFMediaEvent *ev = NULL;
        HRESULT hr = IMFMediaEventGenerator_GetEvent(S.events, MF_EVENT_FLAG_NO_WAIT, &ev);
        if (hr == MF_E_NO_EVENTS_AVAILABLE) {
            if (*want || (want == &S.need_input && S.have_output)) return 1;
            if (GetTickCount64() >= end) return 0;
            Sleep(1);
            continue;
        }
        if (FAILED(hr)) return -1;
        MediaEventType kind = 0;
        IMFMediaEvent_GetType(ev, &kind);
        IMFMediaEvent_Release(ev);
        if (kind == METransformNeedInput) S.need_input++;
        if (kind == METransformHaveOutput) S.have_output++;
        if (kind == MEError) return -1;
    }
}

static IMFSample *make_sample(void) {
    IMFMediaBuffer *buf = NULL;
    IMFSample *sample = NULL;
    if (S.hardware) {
        if (FAILED(MFCreateDXGISurfaceBuffer(&IID_ID3D11Texture2D, (IUnknown *)S.nv12, 0, FALSE, &buf))) return NULL;
        DWORD len = 0;
        IMF2DBuffer *two = NULL;
        if (SUCCEEDED(IMFMediaBuffer_QueryInterface(buf, &IID_IMF2DBuffer, (void **)&two))) {
            IMF2DBuffer_GetContiguousLength(two, &len);
            IMF2DBuffer_Release(two);
        }
        IMFMediaBuffer_SetCurrentLength(buf, len);
    } else {
        DWORD len = S.w * S.h * 3u / 2u;
        BYTE *dst = NULL;
        D3D11_MAPPED_SUBRESOURCE m;
        ID3D11DeviceContext_CopyResource(S.ctx, (ID3D11Resource *)S.readback, (ID3D11Resource *)S.nv12);
        if (FAILED(MFCreateMemoryBuffer(len, &buf))) return NULL;
        if (FAILED(IMFMediaBuffer_Lock(buf, &dst, NULL, NULL))) { IMFMediaBuffer_Release(buf); return NULL; }
        if (FAILED(ID3D11DeviceContext_Map(S.ctx, (ID3D11Resource *)S.readback, 0, D3D11_MAP_READ, 0, &m))) {
            IMFMediaBuffer_Unlock(buf);
            IMFMediaBuffer_Release(buf);
            return NULL;
        }
        for (uint32_t y = 0; y < S.h * 3u / 2u; y++)
            memcpy(dst + (size_t)y * S.w, (BYTE *)m.pData + (size_t)y * m.RowPitch, S.w);
        ID3D11DeviceContext_Unmap(S.ctx, (ID3D11Resource *)S.readback, 0);
        IMFMediaBuffer_Unlock(buf);
        IMFMediaBuffer_SetCurrentLength(buf, len);
    }
    if (SUCCEEDED(MFCreateSample(&sample))) {
        IMFSample_AddBuffer(sample, buf);
        IMFSample_SetSampleTime(sample, S.frame_no * 10000000ll / S.fps);
        IMFSample_SetSampleDuration(sample, 10000000ll / S.fps);
        S.frame_no++;
    }
    IMFMediaBuffer_Release(buf);
    return sample;
}

static int first_nal(const uint8_t *p, DWORD n) {
    for (DWORD i = 0; i + 4 < n && i < 64; i++) {
        if (p[i] || p[i + 1] || p[i + 2] != 1) continue;
        int kind = S.hevc ? p[i + 3] >> 1 & 63 : p[i + 3] & 31;
        if (kind != (S.hevc ? 35 : 9)) return kind;      // these only mark where a picture starts
    }
    return 0;
}

// Takes one finished picture out of the encoder. 0 = nothing ready yet.
static int64_t take_output(uint8_t *out, uint64_t cap) {
    MFT_OUTPUT_STREAM_INFO info = {0};
    MFT_OUTPUT_DATA_BUFFER o = {0};
    DWORD status = 0;
    int64_t size = 0;
    IMFTransform_GetOutputStreamInfo(S.enc, 0, &info);
    if (!(info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
        IMFMediaBuffer *b = NULL;
        if (FAILED(MFCreateSample(&o.pSample))) return -1;
        if (FAILED(MFCreateMemoryBuffer(info.cbSize ? info.cbSize : S.w * S.h * 2u, &b))) { DROP(o.pSample); return -1; }
        IMFSample_AddBuffer(o.pSample, b);
        IMFMediaBuffer_Release(b);
    }
    HRESULT hr = IMFTransform_ProcessOutput(S.enc, 0, 1, &o, &status);
    if (S.async && S.have_output > 0) S.have_output--;
    DROP(o.pEvents);
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        IMFMediaType *t = NULL;
        if (SUCCEEDED(IMFTransform_GetOutputAvailableType(S.enc, 0, 0, &t))) {
            IMFTransform_SetOutputType(S.enc, 0, t, 0);
            IMFMediaType_Release(t);
        }
        DROP(o.pSample);
        return CHANGED;
    }
    if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) { DROP(o.pSample); return 0; }
    if (FAILED(hr) || !o.pSample) { DROP(o.pSample); return -1; }

    IMFMediaBuffer *b = NULL;
    BYTE *p = NULL;
    DWORD n = 0;
    UINT32 key = 0;
    IMFSample_GetUINT32(o.pSample, &MFSampleExtension_CleanPoint, &key);
    if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(o.pSample, &b)) && SUCCEEDED(IMFMediaBuffer_Lock(b, &p, NULL, &n))) {
        // Some encoders leave the stream settings out of key frames.
        DWORD extra = key && S.header_len && first_nal(p, n) != (S.hevc ? NAL_VPS : NAL_SPS) ? S.header_len : 0;
        if ((uint64_t)n + extra <= cap) {
            memcpy(out, S.header, extra);
            memcpy(out + extra, p, n);
            size = (int64_t)n + extra;
        } else {
            size = -1;
        }
        IMFMediaBuffer_Unlock(b);
    }
    DROP(b);
    DROP(o.pSample);
    return size;
}

static int64_t encode(uint8_t *out, uint64_t cap, int key, DWORD wait_ms) {
    if (key) S.want_key = 1;
    if (S.async) {
        // A picture left over from last time must come out before more goes in.
        int r = pump(&S.need_input, wait_ms);
        if (r < 0) return -1;
        if (S.have_output > 0) {
            int64_t n = take_output(out, cap);
            if (n != CHANGED && n != 0) return n;
        }
        if (S.need_input == 0 && pump(&S.need_input, wait_ms) <= 0) return 0;
    }
    if (S.want_key) set_u32(&CODECAPI_AVEncVideoForceKeyFrame, 1);
    IMFSample *sample = make_sample();
    if (!sample) return -1;
    HRESULT hr = IMFTransform_ProcessInput(S.enc, 0, sample, 0);
    IMFSample_Release(sample);
    if (S.async) S.need_input--;
    if (FAILED(hr)) return -1;
    S.want_key = 0;
    for (int tries = 0; tries < 3; tries++) {
        if (S.async) {
            int r = pump(&S.have_output, wait_ms);
            if (r <= 0) return r < 0 ? -1 : 0;
        }
        int64_t n = take_output(out, cap);
        if (n != CHANGED) return n;
    }
    return 0;
}

// Some drivers accept everything and then never deliver, so try three pictures.
static int encoder_delivers(void) {
    static uint8_t scratch[4 << 20];
    for (int i = 0; i < 3; i++) {
        int64_t n = encode(scratch, sizeof scratch, i == 0, 400);
        if (n > 0) return 1;
        if (n < 0) return 0;
    }
    return 0;
}

// Best first: H.265 on the graphics chip, H.264 there, H.264 in software.
static int open_encoder(uint32_t bitrate, int allow_hardware, int allow_hevc) {
    for (int way = !allow_hardware ? 0 : allow_hevc ? 2 : 1; way >= 0; way--) {
        MFT_REGISTER_TYPE_INFO in = { MFMediaType_Video, MFVideoFormat_NV12 };
        MFT_REGISTER_TYPE_INFO out = { MFMediaType_Video, way == 2 ? MFVideoFormat_HEVC : MFVideoFormat_H264 };
        int hw = way > 0;
        S.hevc = way == 2;
        IMFActivate **list = NULL;
        UINT32 count = 0;
        int ok = 0;
        UINT32 flags = hw ? MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER : MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER;
        if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags, &in, &out, &list, &count))) continue;
        for (UINT32 i = 0; i < count; i++) {
            if (!ok && start_encoder(list[i], hw, bitrate)) {
                ok = encoder_delivers();
                if (!ok) close_encoder();
            }
            IMFActivate_Release(list[i]);
        }
        CoTaskMemFree(list);
        if (ok) return 1;
    }
    return 0;
}

// ---- capture ---------------------------------------------------------------

void hs_close(void) {
    close_encoder();
    if (S.dup) IDXGIOutputDuplication_ReleaseFrame(S.dup);
    DROP(S.in_view);
    DROP(S.out_view);
    DROP(S.vp);
    DROP(S.vpe);
    DROP(S.vctx);
    DROP(S.vdev);
    DROP(S.nv12);
    DROP(S.shot);
    DROP(S.dup);
    DROP(S.mgr);
    DROP(S.ctx);
    DROP(S.dev);
    if (S.mf) MFShutdown();
    if (S.awake) SetThreadExecutionState(ES_CONTINUOUS);
    if (S.com) CoUninitialize();
    if (S.timer) timeEndPeriod(1);
    memset(&S, 0, sizeof S);
}

// The graphics chip that drives the main screen, and that screen.
static int find_screen(IDXGIAdapter1 **adapter, IDXGIOutput1 **output) {
    IDXGIFactory1 *f = NULL;
    IDXGIAdapter1 *a = NULL;
    int found = 0;
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&f))) return 0;
    for (UINT i = 0; !found && IDXGIFactory1_EnumAdapters1(f, i, &a) == S_OK; i++) {
        IDXGIOutput *o = NULL;
        for (UINT j = 0; !found && IDXGIAdapter1_EnumOutputs(a, j, &o) == S_OK; j++) {
            DXGI_OUTPUT_DESC d;
            IDXGIOutput_GetDesc(o, &d);
            if (d.AttachedToDesktop && d.DesktopCoordinates.left == 0 && d.DesktopCoordinates.top == 0)
                found = SUCCEEDED(IDXGIOutput_QueryInterface(o, &IID_IDXGIOutput1, (void **)output));
            IDXGIOutput_Release(o);
        }
        if (found) *adapter = a; else IDXGIAdapter1_Release(a);
    }
    IDXGIFactory1_Release(f);
    return found;
}

static int open_converter(void) {
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC c = {0};
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC iv = {0};
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov = {0};
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE rgb = {0}, yuv = {0};
    if (FAILED(ID3D11Device_QueryInterface(S.dev, &IID_ID3D11VideoDevice, (void **)&S.vdev))) return 0;
    if (FAILED(ID3D11DeviceContext_QueryInterface(S.ctx, &IID_ID3D11VideoContext, (void **)&S.vctx))) return 0;
    c.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    c.InputWidth = S.src_w;
    c.InputHeight = S.src_h;
    c.OutputWidth = S.w;
    c.OutputHeight = S.h;
    c.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
    if (FAILED(ID3D11VideoDevice_CreateVideoProcessorEnumerator(S.vdev, &c, &S.vpe))) return 0;
    if (FAILED(ID3D11VideoDevice_CreateVideoProcessor(S.vdev, S.vpe, 0, &S.vp))) return 0;
    iv.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    ov.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    if (FAILED(ID3D11VideoDevice_CreateVideoProcessorInputView(S.vdev, (ID3D11Resource *)S.shot, S.vpe, &iv, &S.in_view))) return 0;
    if (FAILED(ID3D11VideoDevice_CreateVideoProcessorOutputView(S.vdev, (ID3D11Resource *)S.nv12, S.vpe, &ov, &S.out_view))) return 0;
    yuv.YCbCr_Matrix = 1;
    yuv.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    ID3D11VideoContext_VideoProcessorSetStreamColorSpace(S.vctx, S.vp, 0, &rgb);
    ID3D11VideoContext_VideoProcessorSetOutputColorSpace(S.vctx, S.vp, &yuv);
    ID3D11VideoContext_VideoProcessorSetStreamAutoProcessingMode(S.vctx, S.vp, 0, FALSE);
    return 1;
}

// Gets ready to capture, no wider than `max_w`. Returns (width << 16 | height) of
// the video, or < 0.
int64_t hs_open(uint32_t bitrate, uint32_t allow_hardware, uint32_t max_w, uint32_t fps, uint32_t allow_hevc) {
    static const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    IDXGIAdapter1 *adapter = NULL;
    IDXGIOutput1 *output = NULL;
    ID3D10Multithread *mt = NULL;
    D3D11_TEXTURE2D_DESC d = {0};
    DXGI_OUTDUPL_DESC dd;
    UINT token = 0;
    HRESULT hr;
    hs_close();
    S.fps = fps < 5 || fps > 60 ? 60 : fps;
    follow_desktop();
    INPUT nudge = {0};
    nudge.type = INPUT_MOUSE;
    nudge.mi.dwFlags = MOUSEEVENTF_MOVE;      // by nothing: only wakes a dark screen
    SendInput(1, &nudge, sizeof nudge);
    S.awake = SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED) != 0;
    S.timer = timeBeginPeriod(1) == TIMERR_NOERROR;
    S.com = SUCCEEDED(CoInitializeEx(NULL, COINIT_MULTITHREADED));
    S.mf = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    if (!S.mf) { hs_close(); return -1; }
    if (!find_screen(&adapter, &output)) { hs_close(); return -2; }
    hr = D3D11CreateDevice((IDXGIAdapter *)adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, levels, 2, D3D11_SDK_VERSION, &S.dev, NULL, &S.ctx);
    if (SUCCEEDED(hr) && SUCCEEDED(ID3D11Device_QueryInterface(S.dev, &IID_ID3D10Multithread, (void **)&mt))) {
        ID3D10Multithread_SetMultithreadProtected(mt, TRUE);
        ID3D10Multithread_Release(mt);
    }
    if (SUCCEEDED(hr)) hr = IDXGIOutput1_DuplicateOutput(output, (IUnknown *)S.dev, &S.dup);
    IDXGIOutput1_Release(output);
    IDXGIAdapter1_Release(adapter);
    if (FAILED(hr)) { hs_close(); return -3; }

    IDXGIOutputDuplication_GetDesc(S.dup, &dd);
    S.src_w = dd.ModeDesc.Width;
    S.src_h = dd.ModeDesc.Height;
    S.w = S.src_w;
    S.h = S.src_h;
    if (S.w > max_w) { S.h = (uint32_t)((uint64_t)S.h * max_w / S.w); S.w = max_w; }
    S.w &= ~1u;
    S.h &= ~1u;

    d.Width = S.src_w;
    d.Height = S.src_h;
    d.MipLevels = d.ArraySize = d.SampleDesc.Count = 1;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.BindFlags = D3D11_BIND_RENDER_TARGET;
    hr = ID3D11Device_CreateTexture2D(S.dev, &d, NULL, &S.shot);
    d.Width = S.w;
    d.Height = S.h;
    d.Format = DXGI_FORMAT_NV12;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER;
    if (SUCCEEDED(hr)) {
        hr = ID3D11Device_CreateTexture2D(S.dev, &d, NULL, &S.nv12);
        if (FAILED(hr)) {
            d.BindFlags = D3D11_BIND_RENDER_TARGET;
            hr = ID3D11Device_CreateTexture2D(S.dev, &d, NULL, &S.nv12);
        }
    }
    if (SUCCEEDED(hr)) hr = MFCreateDXGIDeviceManager(&token, &S.mgr);
    if (SUCCEEDED(hr)) hr = IMFDXGIDeviceManager_ResetDevice(S.mgr, (IUnknown *)S.dev, token);
    if (FAILED(hr) || !open_converter()) { hs_close(); return -4; }
    if (!open_encoder(bitrate, (int)allow_hardware, allow_hevc != 0)) { hs_close(); return -5; }
    return ((int64_t)S.w << 16) | S.h;
}

int64_t hs_is_hardware(void) { return S.hardware; }
int64_t hs_hevc(void) { return S.hevc; }
int64_t hs_made_us(void) { return S.made_us; }

// Captures and compresses one picture into `out`.
//   > 0  size in bytes      0  nothing changed on screen
//   -1   capture was lost (sign-in screen, UAC, new resolution): call hs_open
// `repeat` sends the last picture again, which sharpens it once things are still.
int64_t hs_frame(uint8_t *out, size_t cap, uint32_t wait_ms, uint32_t key, uint32_t repeat) {
    DXGI_OUTDUPL_FRAME_INFO info;
    D3D11_VIDEO_PROCESSOR_STREAM st = {0};
    IDXGIResource *res = NULL;
    if (!S.dup || !S.enc) return -1;
    if (follow_desktop()) return -1;
    HRESULT hr = IDXGIOutputDuplication_AcquireNextFrame(S.dup, wait_ms, &info, &res);
    if (SUCCEEDED(hr)) {
        ID3D11Texture2D *t = NULL;
        int changed = info.LastPresentTime.QuadPart != 0;
        if (changed && SUCCEEDED(IDXGIResource_QueryInterface(res, &IID_ID3D11Texture2D, (void **)&t))) {
            ID3D11DeviceContext_CopyResource(S.ctx, (ID3D11Resource *)S.shot, (ID3D11Resource *)t);
            ID3D11Texture2D_Release(t);
        }
        IDXGIResource_Release(res);
        IDXGIOutputDuplication_ReleaseFrame(S.dup);
        if (!changed && !key && !repeat) return 0;
    } else if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        if (!key && !repeat) return 0;
    } else {
        return -1;
    }
    LARGE_INTEGER t0, t1, hz;
    QueryPerformanceCounter(&t0);
    st.Enable = TRUE;
    st.pInputSurface = S.in_view;
    if (FAILED(ID3D11VideoContext_VideoProcessorBlt(S.vctx, S.vp, S.out_view, 0, 1, &st))) return -1;
    int64_t size = encode(out, cap, (int)key, 100);
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&hz);
    S.made_us = (uint32_t)((t1.QuadPart - t0.QuadPart) * 1000000 / hz.QuadPart);
    return size;
}

void hs_bitrate(uint32_t bitrate) { set_u32(&CODECAPI_AVEncCommonMeanBitRate, bitrate); }

// ---- mouse and keyboard ----------------------------------------------------

static uint8_t held_keys[512];     // scan code + 256 when extended
static uint8_t held_buttons;

static int64_t play(INPUT *i) {
    follow_desktop();
    return SendInput(1, i, sizeof *i) == 1 ? 1 : 0;
}

// Position on the main screen, 0..65535 in both directions.
int64_t in_move(uint32_t x, uint32_t y) {
    INPUT i = {0};
    i.type = INPUT_MOUSE;
    i.mi.dx = (LONG)(x > 65535u ? 65535u : x);
    i.mi.dy = (LONG)(y > 65535u ? 65535u : y);
    i.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE;
    return play(&i);
}

// 0 left, 1 right, 2 middle, 3 back, 4 forward.
int64_t in_button(uint32_t button, uint32_t down) {
    static const DWORD on[] = { MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_MIDDLEDOWN, MOUSEEVENTF_XDOWN, MOUSEEVENTF_XDOWN };
    static const DWORD off[] = { MOUSEEVENTF_LEFTUP, MOUSEEVENTF_RIGHTUP, MOUSEEVENTF_MIDDLEUP, MOUSEEVENTF_XUP, MOUSEEVENTF_XUP };
    INPUT i = {0};
    if (button > 4) return 0;
    i.type = INPUT_MOUSE;
    i.mi.dwFlags = down ? on[button] : off[button];
    held_buttons = (uint8_t)(down ? held_buttons | (1u << button) : held_buttons & ~(1u << button));
    if (button >= 3) i.mi.mouseData = button == 3 ? XBUTTON1 : XBUTTON2;
    return play(&i);
}

int64_t in_wheel(int32_t amount, uint32_t sideways) {
    INPUT i = {0};
    i.type = INPUT_MOUSE;
    i.mi.dwFlags = sideways ? MOUSEEVENTF_HWHEEL : MOUSEEVENTF_WHEEL;
    i.mi.mouseData = (DWORD)amount;
    return play(&i);
}

// Physical key position, so both PCs can use different keyboard layouts.
int64_t in_key(uint32_t scan, uint32_t extended, uint32_t down) {
    INPUT i = {0};
    if (scan == 0 || scan > 0xff) return 0;
    i.type = INPUT_KEYBOARD;
    held_keys[scan + (extended ? 256u : 0u)] = down != 0;
    i.ki.wScan = (WORD)scan;
    i.ki.dwFlags = KEYEVENTF_SCANCODE | (extended ? KEYEVENTF_EXTENDEDKEY : 0) | (down ? 0 : KEYEVENTF_KEYUP);
    return play(&i);
}

// Lets go of everything still pressed, for when the connection ends mid-press.
int64_t in_release(void) {
    int64_t n = 0;
    for (uint32_t k = 0; k < 512; k++)
        if (held_keys[k]) n += in_key(k & 255u, k > 255, 0);
    for (uint32_t b = 0; b < 5; b++)
        if (held_buttons & (1u << b)) n += in_button(b, 0);
    return n;
}
