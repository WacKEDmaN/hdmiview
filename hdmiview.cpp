// HDMI Viewer - shows, measures and records a USB HDMI capture device or a webcam (Windows 10/11, one .exe).
//
// Media Foundation reads the picture, WASAPI the sound, Direct2D draws everything (picture, status
// line and messages in one go, so nothing flickers). MacroSilicon sticks (MS2109) also say what
// comes in at their HDMI socket: size, rate and dot clock, read over their HID interface (only ever
// read); the capture size and the picture's shape then follow the input by themselves.
//
// From a command line (it asks the viewer that is open, or else opens the device itself):
//   hdmiview --grab picture.png                  one frame, as the device sends it
//   hdmiview --watch 10 report.txt [worst.png]   10 seconds looked at: frames, blank ones, how much changed
//   hdmiview --list report.txt                   the input, the devices and what each can send
//   hdmiview --view picture.png                  (an open viewer) what its window shows
//   hdmiview --frames 5 folder                   (an open viewer) 5 seconds: each frame that changed, as a PNG named by its time (ms)
//   hdmiview --do name                           (an open viewer) a menu entry by its short name: see DO[]
//
// A webcam (or its microphone) is never opened by itself: only a device with a known capture chip's
// USB ID or a name that says capture/HDMI, or the one picked in the Input menu.
//
// build: build.cmd
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <vssym32.h>
#include <shellapi.h>
#include <d2d1.h>
#include <d3d11.h>
#include <d2d1_1.h>
#include <d2d1helper.h>
#include <dwrite.h>
#include <wincodec.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <propvarutil.h>
#include <commdlg.h>
#include <timeapi.h>
#include <mferror.h>
#include <codecapi.h>
#include <strmif.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <setupapi.h>
extern "C" {
#include <hidsdi.h>
#include <hidpi.h>
}
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#define VERSION L"1.1"

template <class T> struct Com {
    T* p = nullptr;
    Com() = default;
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;
    ~Com() { reset(); }
    void reset() { if (p) p->Release(); p = nullptr; }
    T** out() { reset(); return &p; }
    T* operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }
};
static std::string utf8(const std::wstring& w) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}
static std::wstring lower(std::wstring s) { for (auto& c : s) c = (wchar_t)towlower(c); return s; }
static std::wstring fmt(const wchar_t* f, ...) {
    wchar_t b[1024]; va_list a; va_start(a, f); vswprintf(b, 1024, f, a); va_end(a); return b;
}


// ---------------------------------------------------------------- the devices
struct Mode { UINT32 w = 0, h = 0; double fps = 0; GUID sub{}; DWORD index = 0; };
struct Device { std::wstring name, link; };

static std::wstring subName(const GUID& g) {
    if (g == MFVideoFormat_MJPG) return L"MJPG";
    if (g == MFVideoFormat_YUY2) return L"YUY2";
    if (g == MFVideoFormat_NV12) return L"NV12";
    return L"other";
}
static bool isCapture(const Device& d) {
    const std::wstring l = lower(d.link), n = lower(d.name);
    for (const wchar_t* id : { L"vid_534d", L"vid_345f", L"vid_0fd9", L"vid_07ca", L"vid_1cea", L"vid_2935" })   // MacroSilicon (2), Elgato, AVerMedia, ...
        if (l.find(id) != std::wstring::npos) return true;
    return n.find(L"capture") != std::wstring::npos || n.find(L"hdmi") != std::wstring::npos;
}
static std::vector<Device> listDevices(std::vector<IMFActivate*>* keep = nullptr) {
    std::vector<Device> v;
    Com<IMFAttributes> a;
    if (FAILED(MFCreateAttributes(a.out(), 1))) return v;
    a->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    IMFActivate** d = nullptr;
    UINT32 n = 0;
    if (FAILED(MFEnumDeviceSources(a.p, &d, &n))) return v;
    for (UINT32 i = 0; i < n; i++) {
        Device x;
        WCHAR* s = nullptr; UINT32 c = 0;
        if (SUCCEEDED(d[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &s, &c))) { x.name = s; CoTaskMemFree(s); }
        s = nullptr;
        if (SUCCEEDED(d[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &s, &c))) { x.link = s; CoTaskMemFree(s); }
        v.push_back(x);
        if (keep) keep->push_back(d[i]); else d[i]->Release();
    }
    CoTaskMemFree(d);
    return v;
}

// ---------------------------------------------------------------- what comes in (MacroSilicon sticks)
// Over HID: feature report &B5 address -> a byte of the chip's memory. Twelve bytes there: dots a line
// and lines a picture in all, the picture's width and height, the dot clock (10 kHz) and the rate
// (1/100 Hz). Where they are differs between firmwares: each place is tried, and taken only when its
// numbers agree with each other (in all x lines x rate = clock).
struct Input {
    bool known = false, signal = false;
    int w = 0, h = 0, htotal = 0, vtotal = 0;
    double hz = 0, mhz = 0;
    bool same(const Input& o) const { return known == o.known && signal == o.signal && w == o.w && h == o.h && std::fabs(hz - o.hz) < 0.5; }
};
static std::wstring usbId(const std::wstring& link) {       // "vid_xxxx&pid_xxxx" out of a device's path
    const std::wstring l = lower(link);
    const size_t p = l.find(L"vid_");
    return p == std::wstring::npos || l.size() < p + 17 ? L"" : l.substr(p, 17);
}
class InputReader {
    HANDLE h = INVALID_HANDLE_VALUE;
    int len = 0, base = 0;
    Input had;
    std::wstring id;
    int byte(int a) {
        BYTE b[65] = { 0, 0xB5, (BYTE)(a >> 8), (BYTE)a };
        if (!HidD_SetFeature(h, b, (ULONG)len)) return -1;
        BYTE r[65] = {};
        if (!HidD_GetFeature(h, r, (ULONG)len)) return -1;
        return r[4];
    }
    int word(int a) { const int x = byte(a), y = byte(a + 1); return x < 0 || y < 0 ? -1 : x << 8 | y; }
    bool at(int a, Input& i) {
        int v[6];
        for (int k = 0; k < 6; k++) if ((v[k] = word(a + 2 * k)) < 0) return false;
        i.htotal = v[0]; i.vtotal = v[1]; i.w = v[2]; i.h = v[3]; i.mhz = v[4] / 100.0; i.hz = v[5] / 100.0;
        if (i.w < 160 || i.h < 100 || i.w > 8192 || i.h > 4320 || i.htotal <= i.w || i.hz < 10 || i.hz > 250) return false;
        const double mhz = i.htotal * (double)i.vtotal * i.hz / 1e6;
        return std::fabs(mhz - i.mhz) < 0.05 * i.mhz || std::fabs(mhz / 2 - i.mhz) < 0.05 * i.mhz;
    }
public:
    ~InputReader() { close(); }
    void close() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); h = INVALID_HANDLE_VALUE; base = 0; had = Input{}; id.clear(); }
    bool open(const std::wstring& usb) {
        if (h != INVALID_HANDLE_VALUE && usb == id) return true;
        close();
        if (usb.compare(0, 8, L"vid_534d") != 0 && usb.compare(0, 8, L"vid_345f") != 0) return false;   // (only the chips whose registers these are)
        GUID g;
        HidD_GetHidGuid(&g);
        HDEVINFO d = SetupDiGetClassDevsW(&g, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
        if (d == INVALID_HANDLE_VALUE) return false;
        SP_DEVICE_INTERFACE_DATA i{};
        i.cbSize = sizeof i;
        for (DWORD n = 0; h == INVALID_HANDLE_VALUE && SetupDiEnumDeviceInterfaces(d, nullptr, &g, n, &i); n++) {
            alignas(8) BYTE buf[1200];
            auto* p = (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)buf;
            p->cbSize = sizeof *p;
            if (!SetupDiGetDeviceInterfaceDetailW(d, &i, p, sizeof buf, nullptr, nullptr) || lower(p->DevicePath).find(usb) == std::wstring::npos) continue;
            h = CreateFileW(p->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE) continue;
            PHIDP_PREPARSED_DATA q = nullptr;
            HIDP_CAPS c{};
            if (HidD_GetPreparsedData(h, &q)) { HidP_GetCaps(q, &c); HidD_FreePreparsedData(q); }
            len = c.FeatureReportByteLength;
            if (len < 5 || len > 65) { CloseHandle(h); h = INVALID_HANDLE_VALUE; }
        }
        SetupDiDestroyDeviceInfoList(d);
        id = usb;
        return h != INVALID_HANDLE_VALUE;
    }
    Input read() {
        Input i;
        if (h == INVALID_HANDLE_VALUE) return i;
        const int s = byte(0xFA8C);
        if (s < 0) { close(); return i; }
        // (each byte is two requests the stick's own processor answers between frames: asking for them all
        // every time cost it three frames a second. Three that tell the inputs apart, the rest when they change)
        if (base && (s & 1) && had.known && had.signal) {
            const int wl = byte(base + 5), hl = byte(base + 7), fl = byte(base + 10);
            if (wl == (had.w & 255) && hl == (had.h & 255) && fl >= 0 && fl == ((int)std::lround(had.hz * 100) >> 8)) return had;
        }
        static const int where[] = { 0xC6AB, 0xC734 };
        bool ok = base && at(base, i);
        if (!ok) { base = 0; for (int a : where) if (at(a, i)) { base = a; ok = true; break; } }
        if (!ok) i = Input{};
        i.known = ok || !(s & 1);               // (numbers that make no sense: say nothing)
        i.signal = s & 1;
        had = i;
        return i;
    }
};

// ---------------------------------------------------------------- the frames
struct Frame { UINT32 w = 0, h = 0; std::vector<uint32_t> px; uint64_t n = 0; };   // 0x00RRGGBB, top down
using FrameP = std::shared_ptr<Frame>;
struct FrameStats { uint64_t n = 0; double changed = 0, mean = 0; bool blank = false; };   // changed: % of the dots looked at
static double nowS() { LARGE_INTEGER a, f; QueryPerformanceCounter(&a); QueryPerformanceFrequency(&f); return (double)a.QuadPart / (double)f.QuadPart; }

// ---------------------------------------------------------------- pictures to files
static bool savePng(const std::wstring& path, const Frame& f) {
    if (!f.w || f.px.size() != (size_t)f.w * f.h) return false;
    Com<IWICImagingFactory> w;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(w.out())))) return false;
    Com<IWICStream> st;
    Com<IWICBitmapEncoder> en;
    Com<IWICBitmapFrameEncode> fr;
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGR;
    if (FAILED(w->CreateStream(st.out())) || FAILED(st->InitializeFromFilename(path.c_str(), GENERIC_WRITE))) return false;
    if (FAILED(w->CreateEncoder(GUID_ContainerFormatPng, nullptr, en.out())) || FAILED(en->Initialize(st.p, WICBitmapEncoderNoCache))) return false;
    if (FAILED(en->CreateNewFrame(fr.out(), nullptr)) || FAILED(fr->Initialize(nullptr)) || FAILED(fr->SetSize(f.w, f.h))) return false;
    pf = GUID_WICPixelFormat24bppBGR;
    fr->SetPixelFormat(&pf);
    std::vector<BYTE> rows((size_t)f.w * f.h * 3);
    for (size_t i = 0; i < f.px.size(); i++) { const uint32_t c = f.px[i]; rows[3 * i] = (BYTE)c; rows[3 * i + 1] = (BYTE)(c >> 8); rows[3 * i + 2] = (BYTE)(c >> 16); }
    return SUCCEEDED(fr->WritePixels(f.h, f.w * 3, (UINT)rows.size(), rows.data())) && SUCCEEDED(fr->Commit()) && SUCCEEDED(en->Commit());
}
static bool saveText(const std::wstring& path, const std::wstring& s) {
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return false;
    const std::string u = utf8(s);
    fwrite(u.data(), 1, u.size(), f);
    return fclose(f) == 0;
}

// ---------------------------------------------------------------- recording: MP4, H.264 or HEVC, and AAC
struct EncOpt {                                 // the Video settings window's choices
    int codec = 0;                              // 0 H.264, 1 HEVC
    int rc = 0;                                 // 0 automatic bitrate, 1 constant bitrate, 2 variable bitrate, 3 constant quality
    int mbit = 10, quality = 70, speed = 50;    // Mbit/s, quality 1-100, speed (0) to quality (100)
    int key = 2;                                // a keyframe every key seconds (0: the encoder's choice)
    int bf = -1;                                // B-frames (-1: the encoder's choice)
    int prof = 2;                               // H.264: 0 Baseline, 1 Main, 2 High
    int hw = 1;                                 // the graphics card's encoder if there is one
    int scale = 1;                              // enlarged 1x-4x, each dot a square of dots
    int audio = 3;                              // AAC 96, 128, 160, 192 kbit/s
};
static const GUID CA_RC = { STATIC_CODECAPI_AVEncCommonRateControlMode }, CA_MEAN = { STATIC_CODECAPI_AVEncCommonMeanBitRate },
    CA_QUAL = { STATIC_CODECAPI_AVEncCommonQuality }, CA_SPEED = { STATIC_CODECAPI_AVEncCommonQualityVsSpeed },
    CA_GOP = { STATIC_CODECAPI_AVEncMPVGOPSize }, CA_BF = { STATIC_CODECAPI_AVEncMPVDefaultBPictureCount };
static const GUID IID_CodecAPI_ = { 0x901db4c7, 0x31ce, 0x41a2, { 0x85, 0xdc, 0x8f, 0xa0, 0xbf, 0x41, 0xb8, 0xda } };
struct Recorder {
    std::mutex m;
    Com<IMFSinkWriter> wr;
    DWORD vs = 0, as = 0;
    UINT32 w = 0, h = 0;
    double t0 = 0, last = -1;
    bool sound = false;
    LONGLONG audioAt = -1;
    std::atomic<bool> on{ false };
    std::wstring path;
    std::wstring info;                          // the encoder and what it made of the settings
    HRESULT start(const std::wstring& file, const Frame& f, double fps, double shape, bool withSound, const EncOpt& e) {
        std::lock_guard<std::mutex> l(m);
        const UINT32 W0 = f.w & ~1u, H0 = f.h & ~1u;
        UINT32 k = (UINT32)std::clamp(e.scale, 1, 4);
        while (k > 1 && (W0 * k > 4096 || H0 * k > 2304)) k--;          // (H.264 and HEVC level 5.1 at the most)
        const UINT32 W = W0 * k, H = H0 * k;
        const bool hevc = e.codec == 1;
        Com<IMFAttributes> a;
        MFCreateAttributes(a.out(), 2);
        a->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, e.hw || hevc ? TRUE : FALSE);   // (HEVC: only a graphics card's encoder here)
        HRESULT hr = MFCreateSinkWriterFromURL(file.c_str(), nullptr, a.p, wr.out());
        if (FAILED(hr)) return hr;
        if (fps < 5 || fps > 120) fps = 60;
        const UINT32 fn = (UINT32)std::lround(fps * 100), par = (UINT32)std::lround(shape * H / W * 1000);
        const UINT32 bits = e.rc == 1 || e.rc == 2 ? (UINT32)std::clamp(e.mbit, 1, 200) * 1000000u : (UINT32)std::clamp(W * (double)H * fps * (hevc ? 0.14 : 0.22), 4e6, 60e6);
        Com<IMFMediaType> o, i;
        MFCreateMediaType(o.out());
        o->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video); o->SetGUID(MF_MT_SUBTYPE, hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264);
        o->SetUINT32(MF_MT_AVG_BITRATE, bits);
        o->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        o->SetUINT32(MF_MT_MPEG2_PROFILE, hevc ? (UINT32)eAVEncH265VProfile_Main_420_8 : e.prof == 0 ? (UINT32)eAVEncH264VProfile_Base : e.prof == 1 ? (UINT32)eAVEncH264VProfile_Main : (UINT32)eAVEncH264VProfile_High);
        const UINT32 parN = par > 980 && par < 1020 ? 1000 : par;
        MFSetAttributeSize(o.p, MF_MT_FRAME_SIZE, W, H); MFSetAttributeRatio(o.p, MF_MT_FRAME_RATE, fn, 100);
        MFSetAttributeRatio(o.p, MF_MT_PIXEL_ASPECT_RATIO, parN, 1000);   // (players then show the shape chosen here)
        hr = wr->AddStream(o.p, &vs);
        MFCreateMediaType(i.out());
        i->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video); i->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        i->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive); i->SetUINT32(MF_MT_DEFAULT_STRIDE, W * 4);
        MFSetAttributeSize(i.p, MF_MT_FRAME_SIZE, W, H); MFSetAttributeRatio(i.p, MF_MT_FRAME_RATE, fn, 100);
        MFSetAttributeRatio(i.p, MF_MT_PIXEL_ASPECT_RATIO, parN, 1000);   // the same: else the writer squeezes the picture to that shape, black bars at the sides
        // the encoder's settings: given with the input type, then set again and read back (an encoder takes what it can)
        struct Want { const GUID* g; UINT32 v; const wchar_t* name; };
        std::vector<Want> want;
        const UINT32 rcm = e.rc == 1 ? eAVEncCommonRateControlMode_CBR : e.rc == 3 ? eAVEncCommonRateControlMode_Quality : eAVEncCommonRateControlMode_UnconstrainedVBR;
        want.push_back({ &CA_RC, rcm, L"rate control" });
        if (e.rc != 3) want.push_back({ &CA_MEAN, bits, L"bitrate" });
        else want.push_back({ &CA_QUAL, (UINT32)std::clamp(e.quality, 1, 100), L"quality" });
        want.push_back({ &CA_SPEED, (UINT32)std::clamp(e.speed, 0, 100), L"speed" });
        if (e.key > 0) want.push_back({ &CA_GOP, (UINT32)std::lround(fps * e.key), L"keyframes" });
        if (e.bf >= 0 || (!hevc && e.prof == 0)) want.push_back({ &CA_BF, !hevc && e.prof == 0 ? 0u : (UINT32)e.bf, L"B-frames" });
        Com<IMFAttributes> ep;
        MFCreateAttributes(ep.out(), 8);
        for (auto& x : want) ep->SetUINT32(*x.g, x.v);
        if (SUCCEEDED(hr)) hr = wr->SetInputMediaType(vs, i.p, ep.p);
        info.clear();
        if (SUCCEEDED(hr)) {
            Com<IMFTransform> t;
            if (SUCCEEDED(wr->GetServiceForStream(vs, GUID_NULL, IID_IMFTransform, (void**)t.out()))) {
                Com<IMFAttributes> ta;
                WCHAR* s = nullptr; UINT32 c = 0;
                if (SUCCEEDED(t->GetAttributes(ta.out())) && SUCCEEDED(ta->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &s, &c))) { info = s; CoTaskMemFree(s); }
            }
            if (info.empty()) info = hevc ? L"HEVC encoder" : L"Microsoft H.264 encoder (software)";
            Com<ICodecAPI> c;
            std::wstring missed;
            if (SUCCEEDED(wr->GetServiceForStream(vs, GUID_NULL, IID_CodecAPI_, (void**)c.out()))) {
                for (auto& x : want) {
                    VARIANT v; VariantInit(&v); v.vt = VT_UI4; v.ulVal = x.v;
                    c->SetValue(x.g, &v);
                    VARIANT r; VariantInit(&r);
                    const bool got = SUCCEEDED(c->GetValue(x.g, &r)) && (r.vt == VT_UI4 || r.vt == VT_UI8) && (r.vt == VT_UI4 ? r.ulVal : (UINT32)r.ullVal) == x.v;
                    VariantClear(&r);
                    if (!got) missed += (missed.empty() ? L"" : L", ") + std::wstring(x.name);
                }
            } else missed = L"all the settings";
            if (!missed.empty()) info += L" (it did not take: " + missed + L")";
        }
        sound = withSound;
        if (SUCCEEDED(hr) && sound) {
            Com<IMFMediaType> ao, ai;
            MFCreateMediaType(ao.out()); MFCreateMediaType(ai.out());
            for (auto* t : { ao.p, ai.p }) {
                t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio); t->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
                t->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000); t->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            }
            ao->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC); ao->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 12000u + 4000u * (UINT32)std::clamp(e.audio, 0, 3));
            ai->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM); ai->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4); ai->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 192000);
            if (FAILED(wr->AddStream(ao.p, &as)) || FAILED(wr->SetInputMediaType(as, ai.p, nullptr))) hr = E_FAIL;
        }
        if (SUCCEEDED(hr)) hr = wr->BeginWriting();
        if (FAILED(hr)) { wr.reset(); DeleteFileW(file.c_str()); return hr; }
        w = W; h = H; scale = k; path = file; t0 = nowS(); last = -1; audioAt = -1; frames = 0;
        on = true;
        return S_OK;
    }
    void put(DWORD stream, const void* d, size_t bytes, LONGLONG at, LONGLONG dur) {
        Com<IMFMediaBuffer> b;
        Com<IMFSample> s;
        BYTE* p = nullptr;
        if (FAILED(MFCreateMemoryBuffer((DWORD)bytes, b.out())) || FAILED(b->Lock(&p, nullptr, nullptr))) return;
        if (stream == vs && scale == 1) for (UINT32 y = 0; y < h; y++) memcpy(p + (size_t)y * w * 4, (const uint32_t*)d + (size_t)y * srcW, (size_t)w * 4);
        else if (stream == vs) for (UINT32 y = 0; y < h; y += scale) {   // enlarged: each dot a square
            uint32_t* o = (uint32_t*)(p + (size_t)y * w * 4);
            const uint32_t* s = (const uint32_t*)d + (size_t)(y / scale) * srcW;
            for (UINT32 x = 0; x < w; x++) o[x] = s[x / scale];
            for (UINT32 r = 1; r < scale; r++) memcpy(o + (size_t)r * w, o, (size_t)w * 4);
        }
        else memcpy(p, d, bytes);
        b->Unlock(); b->SetCurrentLength((DWORD)bytes);
        if (FAILED(MFCreateSample(s.out()))) return;
        s->AddBuffer(b.p); s->SetSampleTime(at); s->SetSampleDuration(dur);
        wr->WriteSample(stream, s.p);
    }
    UINT32 srcW = 0, scale = 1;
    bool video(const Frame& f) {                // false: the picture changed size (the recording ends)
        if (!on) return true;
        std::lock_guard<std::mutex> l(m);
        if (!on) return true;
        if ((f.w & ~1u) * scale != w || (f.h & ~1u) * scale != h) return false;
        const double t = nowS() - t0;
        srcW = f.w;
        put(vs, f.px.data(), (size_t)w * h * 4, (LONGLONG)(t * 1e7), last < 0 ? 166667 : (LONGLONG)((t - last) * 1e7));
        last = t;
        frames++;
        return true;
    }
    void audio(const int16_t* d, size_t frames) {
        if (!on) return;
        std::lock_guard<std::mutex> l(m);
        if (!on || !sound) return;
        const LONGLONG dur = (LONGLONG)frames * 10000000 / 48000, now = (LONGLONG)((nowS() - t0) * 1e7) - dur;
        if (audioAt < 0 || std::llabs(audioAt - now) > 1500000) audioAt = std::max<LONGLONG>(now, std::max<LONGLONG>(audioAt, 0));   // (a gap: on from the clock)
        put(as, d, frames * 4, audioAt, dur);
        audioAt += dur;
    }
    uint64_t frames = 0;
    double stop() {                             // -> seconds recorded (-1: not one picture: no file)
        std::lock_guard<std::mutex> l(m);
        if (!on) return 0;
        on = false;
        const double s = nowS() - t0;
        wr->Finalize();
        wr.reset();
        if (!frames) { DeleteFileW(path.c_str()); return -1; }
        return s;
    }
};
static Recorder rec;

// ---------------------------------------------------------------- moving pictures, kept in memory then written: a GIF, or single frames
struct Clip {
    std::mutex m;
    std::atomic<bool> on{ false }, busy{ false };
    bool gif = false;
    double t0 = 0, next = 0, secs = 0;
    struct Shot { double t; FrameP f; };
    std::vector<Shot> shots;
    size_t most = 0;
    void start(bool asGif, double seconds) {
        std::lock_guard<std::mutex> l(m);
        shots.clear(); gif = asGif; secs = seconds; most = asGif ? 1500 : 240; t0 = nowS(); next = 0; on = true;
    }
    static FrameP half(const Frame& f) {        // smaller, each dot the mean of 2 x 2 (a GIF over 640 dots wide is huge)
        auto o = std::make_shared<Frame>();
        o->w = f.w / 2; o->h = f.h / 2; o->px.resize((size_t)o->w * o->h);
        for (UINT32 y = 0; y < o->h; y++) for (UINT32 x = 0; x < o->w; x++) {
            const uint32_t *p = &f.px[(size_t)(2 * y) * f.w + 2 * x], *q = p + f.w;
            uint32_t c = 0;
            for (int k = 0; k < 24; k += 8) c |= (((p[0] >> k & 255) + (p[1] >> k & 255) + (q[0] >> k & 255) + (q[1] >> k & 255)) / 4) << k;
            o->px[(size_t)y * o->w + x] = c;
        }
        return o;
    }
    void add(const FrameP& f) {                 // (the capture thread) each frame that differs from the last one kept
        if (!on) return;
        std::lock_guard<std::mutex> l(m);
        const double t = nowS() - t0;
        if (!on) return;
        if (t > secs || shots.size() >= most) { on = false; return; }
        if (gif) {
            if (t < next) return;               // 25 a second
            next = std::max(next + 0.04, t - 0.04);
            FrameP s = f->w > 800 ? half(*f) : std::make_shared<Frame>(*f);
            if (!shots.empty() && shots.back().f->w == s->w && shots.back().f->px == s->px) return;
            if (!shots.empty() && shots.back().f->w != s->w) return;
            shots.push_back({ t, s });
        } else if (shots.empty() || shots.back().f->w != f->w || shots.back().f->px != f->px) shots.push_back({ t, std::make_shared<Frame>(*f) });
    }
    std::vector<Shot> take(double& end) { std::lock_guard<std::mutex> l(m); on = false; end = std::min(nowS() - t0, secs); return std::move(shots); }
    static bool saveGif(const std::wstring& path, const std::vector<Shot>& v, double end) {
        if (v.empty()) return false;
        Com<IWICImagingFactory> w;
        Com<IWICStream> st;
        Com<IWICBitmapEncoder> en;
        Com<IWICMetadataQueryWriter> gm;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(w.out()))) || FAILED(w->CreateStream(st.out())) ||
            FAILED(st->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) || FAILED(w->CreateEncoder(GUID_ContainerFormatGif, nullptr, en.out())) || FAILED(en->Initialize(st.p, WICBitmapEncoderNoCache))) return false;
        if (SUCCEEDED(en->GetMetadataQueryWriter(gm.out()))) {   // round and round
            PROPVARIANT p;
            PropVariantInit(&p);
            BYTE app[11], rep[5] = { 3, 1, 0, 0, 0 };
            memcpy(app, "NETSCAPE2.0", 11);
            p.vt = VT_UI1 | VT_VECTOR; p.caub.cElems = 11; p.caub.pElems = app; gm->SetMetadataByName(L"/appext/application", &p);
            p.caub.cElems = 5; p.caub.pElems = rep; gm->SetMetadataByName(L"/appext/data", &p);
        }
        int at = 0;                             // (hundredths of a second written: each delay from the true times)
        for (size_t i = 0; i < v.size(); i++) {
            const Frame& f = *v[i].f;
            Com<IWICBitmap> b;
            Com<IWICPalette> pal;
            Com<IWICFormatConverter> cv;
            Com<IWICBitmapFrameEncode> fr;
            Com<IWICMetadataQueryWriter> mq;
            if (FAILED(w->CreateBitmapFromMemory(f.w, f.h, GUID_WICPixelFormat32bppBGR, f.w * 4, (UINT)f.px.size() * 4, (BYTE*)f.px.data(), b.out())) || FAILED(w->CreatePalette(pal.out())) ||
                FAILED(pal->InitializeFromBitmap(b.p, 256, FALSE)) || FAILED(w->CreateFormatConverter(cv.out())) ||
                FAILED(cv->Initialize(b.p, GUID_WICPixelFormat8bppIndexed, WICBitmapDitherTypeNone, pal.p, 0, WICBitmapPaletteTypeCustom)) || FAILED(en->CreateNewFrame(fr.out(), nullptr)) ||
                FAILED(fr->Initialize(nullptr)) || FAILED(fr->SetSize(f.w, f.h))) return false;
            WICPixelFormatGUID pf = GUID_WICPixelFormat8bppIndexed;
            fr->SetPixelFormat(&pf); fr->SetPalette(pal.p);
            const int to = (int)std::lround(((i + 1 < v.size() ? v[i + 1].t : std::max(end, v[i].t + 0.5)) - v[0].t) * 100), d = std::max(2, to - at);
            at += d;
            if (SUCCEEDED(fr->GetMetadataQueryWriter(mq.out()))) { PROPVARIANT p; PropVariantInit(&p); p.vt = VT_UI2; p.uiVal = (USHORT)std::min(d, 65000); mq->SetMetadataByName(L"/grctlext/Delay", &p); }
            if (FAILED(fr->WriteSource(cv.p, nullptr)) || FAILED(fr->Commit())) return false;
        }
        return SUCCEEDED(en->Commit());
    }
};
static Clip clip;

// ---------------------------------------------------------------- sound: the capture device's own input, played
struct Sound {
    std::thread t;
    std::atomic<bool> quit{ false }, mute{ false }, running{ false }, hold{ false };   // hold: a video file is playing
    std::atomic<int> volume{ 100 };
    std::atomic<float> peak{ 0 };
    std::mutex m;
    std::wstring want;                          // the USB ID whose sound to play ("" none)
    void set(const std::wstring& usb) { std::lock_guard<std::mutex> l(m); want = usb; }
    std::wstring get() { std::lock_guard<std::mutex> l(m); return want; }
    void start() { t = std::thread([this] { CoInitializeEx(nullptr, COINIT_MULTITHREADED); while (!quit) { const std::wstring u = get(); if (!u.empty()) play(u); running = false; for (int i = 0; i < 20 && !quit; i++) Sleep(50); } CoUninitialize(); }); }
    void stop() { quit = true; if (t.joinable()) t.join(); }
    static WAVEFORMATEX pcm(int ch, int hz) { WAVEFORMATEX f{}; f.wFormatTag = WAVE_FORMAT_PCM; f.nChannels = (WORD)ch; f.nSamplesPerSec = (DWORD)hz; f.wBitsPerSample = 16; f.nBlockAlign = (WORD)(2 * ch); f.nAvgBytesPerSec = (DWORD)(hz * 2 * ch); return f; }
    void play(const std::wstring& usb) {
        static const PROPERTYKEY whose = { { 0xb3f8fa53, 0x0004, 0x438e, { 0x90, 0x03, 0x51, 0xa4, 0x6e, 0x13, 0x9b, 0xfc } }, 2 };   // the endpoint's device
        static const PROPERTYKEY devFormat = { { 0xf19f064d, 0x082c, 0x4e27, { 0xbc, 0x73, 0x68, 0x82, 0xa1, 0xbb, 0x8e, 0x4c } }, 0 };
        Com<IMMDeviceEnumerator> en;
        Com<IMMDeviceCollection> all;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(en.out()))) || FAILED(en->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, all.out()))) return;
        UINT n = 0;
        all->GetCount(&n);
        Com<IMMDevice> in, out;
        bool pairs = false;                     // the MS2109's old descriptor: one channel at 96 kHz that is really two at 48
        for (UINT i = 0; i < n; i++) {
            Com<IMMDevice> d;
            Com<IPropertyStore> ps;
            if (FAILED(all->Item(i, d.out())) || FAILED(d->OpenPropertyStore(STGM_READ, ps.out()))) continue;
            PROPVARIANT v;
            PropVariantInit(&v);
            const bool mine = SUCCEEDED(ps->GetValue(whose, &v)) && v.vt == VT_LPWSTR && lower(v.pwszVal).find(usb) != std::wstring::npos;
            PropVariantClear(&v);
            if (!mine) continue;
            if (SUCCEEDED(ps->GetValue(devFormat, &v)) && v.vt == VT_BLOB && v.blob.cbSize >= sizeof(WAVEFORMATEX)) {
                auto* f = (const WAVEFORMATEX*)v.blob.pBlobData;
                pairs = f->nChannels == 1 && f->nSamplesPerSec == 96000;
            }
            PropVariantClear(&v);
            in.p = d.p; d.p = nullptr;
            break;
        }
        if (!in || FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, out.out()))) return;
        Com<IAudioClient> ci, co;
        if (FAILED(in->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)ci.out())) || FAILED(out->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)co.out()))) return;
        const DWORD fl = 0x80000000u | 0x08000000u;   // AUTOCONVERTPCM, SRC_DEFAULT_QUALITY
        WAVEFORMATEX fi = pairs ? pcm(1, 96000) : pcm(2, 48000), fo = pcm(2, 48000);
        if (FAILED(ci->Initialize(AUDCLNT_SHAREMODE_SHARED, fl, 1000000, 0, &fi, nullptr)) || FAILED(co->Initialize(AUDCLNT_SHAREMODE_SHARED, fl, 1000000, 0, &fo, nullptr))) return;
        Com<IAudioCaptureClient> cc;
        Com<IAudioRenderClient> rc;
        UINT32 room = 0;
        if (FAILED(ci->GetService(__uuidof(IAudioCaptureClient), (void**)cc.out())) || FAILED(co->GetService(__uuidof(IAudioRenderClient), (void**)rc.out())) || FAILED(co->GetBufferSize(&room))) return;
        std::deque<int16_t> q;
        bool primed = false;
        ci->Start(); co->Start();
        running = true;
        while (!quit && get() == usb) {
            UINT32 k = 0;
            HRESULT hr;
            while (SUCCEEDED(hr = cc->GetNextPacketSize(&k)) && k) {
                BYTE* p = nullptr;
                UINT32 fr = 0;
                DWORD f = 0;
                if (FAILED(hr = cc->GetBuffer(&p, &fr, &f, nullptr, nullptr))) break;
                std::vector<int16_t> b((size_t)fr * fi.nChannels);
                if (!(f & AUDCLNT_BUFFERFLAGS_SILENT)) memcpy(b.data(), p, b.size() * 2);
                cc->ReleaseBuffer(fr);
                b.resize(b.size() & ~(size_t)1);
                if (!hold) rec.audio(b.data(), b.size() / 2);
                int top = 0;
                for (int16_t s : b) top = std::max(top, std::abs((int)s));
                peak = std::max(peak * 0.9f, (float)top / 32768.f);
                const int v = mute || hold ? 0 : volume.load();
                for (int16_t s : b) q.push_back((int16_t)std::clamp(s * v / 100, -32768, 32767));
            }
            if (FAILED(hr)) break;
            if (q.size() > 2 * 48 * 120) q.erase(q.begin(), q.end() - 2 * 48 * 40);   // over 120 ms behind: back to 40
            if (!primed && q.size() >= 2 * 48 * 30) primed = true;
            UINT32 full = 0;
            if (FAILED(co->GetCurrentPadding(&full))) break;
            const UINT32 give = std::min<UINT32>(std::min<UINT32>(room, 48 * 40) > full ? std::min<UINT32>(room, 48 * 40) - full : 0, (UINT32)(q.size() / 2));
            BYTE* p = nullptr;
            if (primed && give && SUCCEEDED(rc->GetBuffer(give, &p))) {
                std::copy(q.begin(), q.begin() + give * 2, (int16_t*)p);
                q.erase(q.begin(), q.begin() + give * 2);
                rc->ReleaseBuffer(give, 0);
            } else if (primed && q.empty() && !full) primed = false;
            Sleep(5);
        }
        ci->Stop(); co->Stop();
        peak = 0;
    }
};
static Sound snd;

static std::atomic<bool> playing{ false };     // a video file is shown instead of the capture
static std::wstring ini, shots;                 // hdmiview.ini, the captures folder

// a device's own settings, kept in hdmiview.ini in a section of its own ("device vid_046d&pid_082d&mi_00_7&2a2...")
static std::wstring devKey(const std::wstring& link) {
    std::wstring l = lower(link);
    size_t a = l.find(L"usb#"); a = a == std::wstring::npos ? l.find(L"vid_") : a + 4;
    if (a == std::wstring::npos) a = 0;
    size_t b = l.find(L"#{", a);
    std::wstring k = l.substr(a, b == std::wstring::npos ? std::wstring::npos : b - a);
    for (auto& c : k) if (c == L'#' || c == L'\\' || c == L'[' || c == L']' || c == L'=') c = L'_';
    return L"device " + k.substr(0, 120);
}
// the camera's own controls (DirectShow's VideoProcAmp and CameraControl, which UVC webcams answer)
struct Ctl { int kind = 0, prop = 0; long lo = 0, hi = 0, stepv = 1, def = 0, caps = 0, val = 0, flags = 0; std::wstring name; };
static const wchar_t* const AMP_NAME[] = { L"Brightness", L"Contrast", L"Hue", L"Saturation", L"Sharpness", L"Gamma", L"Colour", L"White balance", L"Backlight compensation", L"Gain", L"Power line (Hz)" };
static const wchar_t* const CAM_NAME[] = { L"Pan", L"Tilt", L"Roll", L"Zoom", L"Exposure", L"Iris", L"Focus" };

// ---------------------------------------------------------------- the capture
struct Capture {
    std::mutex m;
    FrameP frame;
    FrameStats last;
    std::wstring status = L"Starting";
    std::vector<Device> devices;
    std::vector<Mode> modes;
    std::wstring wantLink;                  // "" = the first capture device
    std::wstring openLink;
    bool follow = true;                     // the size and rate from the input
    Input input;
    UINT32 wantW = 1280, wantH = 720;       // (not following, or the input unknown)
    double wantFps = 0;                     // 0 = the fastest
    GUID wantSub{};
    Mode mode;
    double fps = 0;                         // measured
    std::atomic<bool> quit{ false }, reopen{ false };
    std::atomic<HWND> wnd{ nullptr };
    std::thread t, ti;
    bool primary = true;                    // the single view's (its sound, GIFs, recordings); false: a scene's
    // this device's own settings (hdmiview.ini, its section): flips and turn applied as each frame arrives
    std::atomic<int> fliph{ 0 }, flipv{ 0 }, rot{ 0 };
    std::wstring cfgFor;                    // the device whose settings are loaded
    std::vector<Ctl> ctls;                  // what its camera controls are (in the lock)
    std::vector<Ctl> pend;                  // controls to set, by the capture thread (in the lock)
    std::wstring name;                      // the open device's name
    std::atomic<int> gen{ 0 };              // counts the device opening (the settings window builds itself again)
    void setCtl(const Ctl& c) { std::lock_guard<std::mutex> l(m); pend.push_back(c); for (auto& x : ctls) if (x.kind == c.kind && x.prop == c.prop) { x.val = c.val; x.flags = c.flags; } }
    void saveCfg() {                        // (in the lock or not: what it reads is the caller's)
        if (cfgFor.empty()) return;
        const std::wstring sec = devKey(cfgFor);
        auto wr = [&](const wchar_t* k, const std::wstring& v) { WritePrivateProfileStringW(sec.c_str(), k, v.c_str(), ini.c_str()); };
        wr(L"name", name); wr(L"follow", follow ? L"1" : L"0"); wr(L"w", fmt(L"%u", wantW)); wr(L"h", fmt(L"%u", wantH));
        wr(L"fps100", fmt(L"%d", (int)std::lround(wantFps * 100))); wr(L"kind", subName(wantSub));
        wr(L"fliph", fmt(L"%d", fliph.load())); wr(L"flipv", fmt(L"%d", flipv.load())); wr(L"rotate", fmt(L"%d", rot.load()));
        for (auto& c : ctls) wr(fmt(L"c%d_%d", c.kind, c.prop).c_str(), fmt(L"%ld,%ld", c.val, c.flags));
    }
    void loadCfg(const std::wstring& link, const std::wstring& nm) {   // (in the lock) a device opened: its settings
        cfgFor = link; name = nm;
        const std::wstring sec = devKey(link);
        const bool stick = usbId(link).compare(0, 8, L"vid_534d") == 0 || usbId(link).compare(0, 8, L"vid_345f") == 0;
        wchar_t b[64];
        GetPrivateProfileStringW(sec.c_str(), L"kind", L"", b, 64, ini.c_str());
        if (b[0]) {
            follow = GetPrivateProfileIntW(sec.c_str(), L"follow", 0, ini.c_str()) != 0;
            wantW = GetPrivateProfileIntW(sec.c_str(), L"w", 0, ini.c_str()); wantH = GetPrivateProfileIntW(sec.c_str(), L"h", 0, ini.c_str());
            wantFps = GetPrivateProfileIntW(sec.c_str(), L"fps100", 0, ini.c_str()) / 100.0;
            wantSub = !wcscmp(b, L"YUY2") ? MFVideoFormat_YUY2 : !wcscmp(b, L"NV12") ? MFVideoFormat_NV12 : MFVideoFormat_MJPG;
        } else if (!stick || !primary) {    // never set: a webcam its biggest MJPEG picture at 24 a second or more (the stick: as before)
            if (!stick) { follow = false; wantW = wantH = 0; wantFps = 0; wantSub = MFVideoFormat_MJPG; }
        }
        fliph = GetPrivateProfileIntW(sec.c_str(), L"fliph", 0, ini.c_str()) & 1;
        flipv = GetPrivateProfileIntW(sec.c_str(), L"flipv", 0, ini.c_str()) & 1;
        rot = GetPrivateProfileIntW(sec.c_str(), L"rotate", 0, ini.c_str()) & 3;
    }

    void say(const std::wstring& s) { bool n; { std::lock_guard<std::mutex> l(m); n = status != s; status = s; } if (HWND w = wnd; w && n) PostMessageW(w, WM_APP, 0, 0); }
    void start() { quit = false; reopen = false; t = std::thread([this] { run(); }); ti = std::thread([this] { inputs(); }); }
    void stop() { quit = true; if (t.joinable()) t.join(); if (ti.joinable()) ti.join(); std::lock_guard<std::mutex> l(m); frame.reset(); }
    void nap(int ms) { for (int i = 0; i < ms / 50 && !quit && !reopen; i++) Sleep(50); }

    void run() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        while (!quit) { reopen = false; session(); if (!quit && !reopen) nap(1500); }
        CoUninitialize();
    }
    // what comes in, looked at twice a second; a new size or rate, seen twice running: the capture set again
    void inputs() {
        InputReader r;
        Input before;
        while (!quit) {
            std::wstring link;
            { std::lock_guard<std::mutex> l(m); link = openLink; }
            Input i;
            if (!link.empty() && r.open(usbId(link))) i = r.read();
            if (i.same(before)) {
                bool changed, again;
                {
                    std::lock_guard<std::mutex> l(m);
                    changed = !i.same(input);
                    input = i;
                    again = changed && follow && i.known && i.signal && mode.w && pick(modes) && !sameMode(*pick(modes), mode);
                }
                if (again) reopen = true;
                if (changed) if (HWND w = wnd) PostMessageW(w, WM_APP, 3, 0);
            }
            const bool steady = i.same(before);
            before = i;
            for (int k = 0; k < (steady && i.signal ? 25 : 8) && !quit; k++) Sleep(40);   // (once a second; sooner while it changes)
        }
    }
    static bool sameMode(const Mode& a, const Mode& b) { return a.w == b.w && a.h == b.h && a.sub == b.sub && std::fabs(a.fps - b.fps) < 0.1; }
    // (in the lock) the mode to use: the input's own size and rate, or the one chosen by hand
    const Mode* pick(const std::vector<Mode>& ms) const {
        const Mode* best = nullptr;
        double bs = -1e300;
        const bool in = follow && input.known && input.signal && input.w;
        const double W = in ? input.w : wantW, H = in ? input.h : wantH, hz = in ? input.hz : wantFps;
        if (!in && !W) {                    // (a webcam never set: its biggest MJPEG picture at 24 a second or more)
            for (auto& x : ms) {
                const double s = (x.sub == MFVideoFormat_MJPG ? 4e9 : 0) + (x.fps >= 24 ? 2e9 : 0) + (double)x.w * x.h * 100 + std::min(x.fps, 60.0);
                if (s > bs) { bs = s; best = &x; }
            }
            return best;
        }
        for (auto& x : ms) {
            double s = x.w == W && x.h == H ? 1e7 : 0;
            if (!s) {                       // no such size: the smallest that holds it, its shape as near as can be
                s = -std::fabs((double)x.w * x.h - W * H) / 1000 - 3000 * std::fabs((double)x.w / x.h - W / H);
                if (x.w < W || x.h < H) s -= 20000;
            }
            s += hz > 0 ? -20 * std::fabs(x.fps - hz) : std::min(x.fps, 60.0) * 10;
            if (in) s += x.sub == MFVideoFormat_MJPG ? 2 : x.sub == MFVideoFormat_YUY2 ? 1 : 0; else if (x.sub == wantSub) s += 3;
            if (s > bs) { bs = s; best = &x; }
        }
        return best;
    }
    void session() {
        std::vector<IMFActivate*> act;
        auto devs = listDevices(&act);
        struct Rel { std::vector<IMFActivate*>& a; ~Rel() { for (auto* p : a) p->Release(); } } rel{ act };
        int which = -1;
        std::wstring want;
        { std::lock_guard<std::mutex> l(m); devices = devs; want = wantLink; }
        for (size_t i = 0; i < devs.size(); i++) if (!want.empty() && devs[i].link == want) which = (int)i;
        if (which < 0 && want.empty()) for (size_t i = 0; i < devs.size() && which < 0; i++) if (isCapture(devs[i])) which = (int)i;
        if (which < 0) {
            { std::lock_guard<std::mutex> l(m); openLink.clear(); }
            if (primary) snd.set(L"");
            say(want.empty() ? L"No HDMI capture device found. Plug it in, or pick one in the Input menu." : L"The chosen device is not plugged in."); return;
        }
        const Device dev = devs[(size_t)which];
        bool wait;
        { std::lock_guard<std::mutex> l(m); if (openLink != dev.link) input = Input{}; openLink = dev.link; if (cfgFor != dev.link) loadCfg(dev.link, dev.name); wait = follow && !input.known && usbId(dev.link).compare(0, 8, L"vid_534d") == 0; }
        for (int i = 0; wait && i < 40 && !quit; i++) { Sleep(40); std::lock_guard<std::mutex> l(m); wait = !input.known; }   // (what comes in, before the size is chosen)
        if (primary) snd.set(isCapture(dev) ? usbId(dev.link) : L"");
        Com<IMFMediaSource> src;
        HRESULT hr = act[(size_t)which]->ActivateObject(IID_PPV_ARGS(src.out()));
        if (FAILED(hr)) { say(fmt(L"%ls will not open (%08lX)", dev.name.c_str(), (unsigned long)hr)); return; }
        // its camera controls: what they are, then what was set for it before
        Com<IAMVideoProcAmp> amp;
        Com<IAMCameraControl> cam;
        src->QueryInterface(IID_IAMVideoProcAmp, (void**)amp.out());
        src->QueryInterface(IID_IAMCameraControl, (void**)cam.out());
        {
            std::vector<Ctl> cs;
            const std::wstring sec = devKey(dev.link);
            for (int kind = 0; kind < 2; kind++) for (int pr = 0; pr < (kind ? 7 : 11); pr++) {
                Ctl c; c.kind = kind; c.prop = pr; c.name = kind ? CAM_NAME[pr] : AMP_NAME[pr];
                const HRESULT h1 = kind ? (cam ? cam->GetRange(pr, &c.lo, &c.hi, &c.stepv, &c.def, &c.caps) : E_FAIL) : (amp ? amp->GetRange(pr, &c.lo, &c.hi, &c.stepv, &c.def, &c.caps) : E_FAIL);
                if (FAILED(h1) || c.hi <= c.lo) continue;
                if (FAILED(kind ? cam->Get(pr, &c.val, &c.flags) : amp->Get(pr, &c.val, &c.flags))) { c.val = c.def; c.flags = c.caps & 1 ? 1 : 2; }
                wchar_t b[64];
                GetPrivateProfileStringW(sec.c_str(), fmt(L"c%d_%d", kind, pr).c_str(), L"", b, 64, ini.c_str());
                long v = 0, f = 0;
                if (b[0] && swscanf(b, L"%ld,%ld", &v, &f) == 2 && v >= c.lo && v <= c.hi && f) {
                    if (SUCCEEDED(kind ? cam->Set(pr, v, f) : amp->Set(pr, v, f))) { c.val = v; c.flags = f; }
                }
                cs.push_back(c);
            }
            std::lock_guard<std::mutex> l(m); ctls = cs; pend.clear();
        }
        gen++;
        Com<IMFAttributes> at;
        MFCreateAttributes(at.out(), 2);
        at->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
        Com<IMFSourceReader> rd;
        hr = MFCreateSourceReaderFromMediaSource(src.p, at.p, rd.out());
        if (FAILED(hr)) { say(fmt(L"The device will not start (%08lX)", (unsigned long)hr)); src->Shutdown(); return; }
        const DWORD V = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM;
        std::vector<Mode> ms;
        for (DWORD i = 0;; i++) {
            Com<IMFMediaType> mt;
            if (FAILED(rd->GetNativeMediaType(V, i, mt.out()))) break;
            Mode x;
            x.index = i;
            UINT32 num = 0, den = 1;
            MFGetAttributeSize(mt.p, MF_MT_FRAME_SIZE, &x.w, &x.h);
            MFGetAttributeRatio(mt.p, MF_MT_FRAME_RATE, &num, &den);
            x.fps = den ? (double)num / den : 0;
            mt->GetGUID(MF_MT_SUBTYPE, &x.sub);
            bool dup = false;
            for (auto& o : ms) dup |= o.w == x.w && o.h == x.h && o.sub == x.sub && std::fabs(o.fps - x.fps) < 0.1;
            if (x.w && !dup) ms.push_back(x);
        }
        std::sort(ms.begin(), ms.end(), [](const Mode& a, const Mode& b) { return a.w * a.h != b.w * b.h ? a.w * a.h > b.w * b.h : a.fps > b.fps; });
        Mode use;
        { std::lock_guard<std::mutex> l(m); modes = ms; if (const Mode* b = pick(ms)) use = *b; }
        if (!use.w) { say(L"The device offers no pictures"); src->Shutdown(); return; }
        Com<IMFMediaType> nat, rgb;
        rd->GetNativeMediaType(V, use.index, nat.out());
        hr = rd->SetCurrentMediaType(V, nullptr, nat.p);
        MFCreateMediaType(rgb.out());
        rgb->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        rgb->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        if (SUCCEEDED(hr)) hr = rd->SetCurrentMediaType(V, nullptr, rgb.p);
        if (FAILED(hr)) { say(fmt(L"The device will not send %ux%u (%08lX)", use.w, use.h, (unsigned long)hr)); src->Shutdown(); return; }
        Com<IMFMediaType> cur;
        UINT32 w = use.w, h = use.h;
        LONG stride = (LONG)w * 4;
        if (SUCCEEDED(rd->GetCurrentMediaType(V, cur.out()))) {
            MFGetAttributeSize(cur.p, MF_MT_FRAME_SIZE, &w, &h);
            UINT32 s = 0;
            if (SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &s))) stride = (LONG)s;
        }
        { std::lock_guard<std::mutex> l(m); mode = use; status = L""; }
        if (HWND hw = wnd) PostMessageW(hw, WM_APP, 1, 0);

        std::vector<FrameP> pool;               // (frames used again once nobody has them)
        FrameP before;
        uint64_t n = 0;
        int fails = 0;
        ULONGLONG t0 = GetTickCount64();
        uint64_t n0 = 0;
        while (!quit && !reopen) {
            {
                std::vector<Ctl> ps;
                { std::lock_guard<std::mutex> l(m); ps.swap(pend); }
                for (auto& c : ps) { if (c.kind) { if (cam) cam->Set(c.prop, c.val, c.flags); } else if (amp) amp->Set(c.prop, c.val, c.flags); }
            }
            DWORD si = 0, fl = 0;
            LONGLONG ts = 0;
            Com<IMFSample> sm;
            hr = rd->ReadSample(V, 0, &si, &fl, &ts, sm.out());
            if (FAILED(hr) || (fl & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM))) {
                say(hr == (HRESULT)0xC00D3EA3 ? L"Another program has the device (the Windows Camera app?). Close it: this starts by itself." :
                    fmt(L"The device stopped (%08lX). Trying again.", (unsigned long)hr));
                break;
            }
            if (!sm) { if (++fails > 400) { say(L"No pictures from the device"); break; } Sleep(5); continue; }
            fails = 0;
            Com<IMFMediaBuffer> mb;
            if (FAILED(sm->ConvertToContiguousBuffer(mb.out()))) continue;
            BYTE* p = nullptr;
            DWORD len = 0;
            if (FAILED(mb->Lock(&p, nullptr, &len))) continue;
            const LONG as = std::labs(stride);
            const int fh = fliph, fv = flipv, rt = rot;
            const UINT32 ow = rt & 1 ? h : w, oh = rt & 1 ? w : h;    // (turned a quarter: wide becomes tall)
            FrameP f;
            for (auto& p2 : pool) if (p2.use_count() == 1 && p2->w == ow && p2->h == oh) { f = p2; break; }
            if (!f) { f = std::make_shared<Frame>(); f->w = ow; f->h = oh; f->px.resize((size_t)ow * oh); pool.push_back(f); if (pool.size() > 8) pool.erase(pool.begin()); }
            auto& now = f->px;
            if (len >= (DWORD)as * h) {
                if (!fh && !fv && !rt)
                    for (UINT32 y = 0; y < h; y++) {
                        const uint32_t* s = (const uint32_t*)(p + (size_t)(stride < 0 ? h - 1 - y : y) * (size_t)as);
                        for (UINT32 x = 0; x < w; x++) now[(size_t)y * w + x] = s[x] & 0xFFFFFFu;
                    }
                else
                    for (UINT32 y = 0; y < h; y++) {    // flipped and turned: each dot where it ends up
                        const uint32_t* s = (const uint32_t*)(p + (size_t)(stride < 0 ? h - 1 - y : y) * (size_t)as);
                        const UINT32 yy = fv ? h - 1 - y : y;
                        for (UINT32 x = 0; x < w; x++) {
                            const UINT32 xx = fh ? w - 1 - x : x;
                            UINT32 X = xx, Y = yy;
                            if (rt == 1) { X = h - 1 - yy; Y = xx; } else if (rt == 2) { X = w - 1 - xx; Y = h - 1 - yy; } else if (rt == 3) { X = yy; Y = w - 1 - xx; }
                            now[(size_t)Y * ow + X] = s[x] & 0xFFFFFFu;
                        }
                    }
            }
            mb->Unlock();
            FrameStats st;
            st.n = ++n;
            size_t seen = 0, diff = 0;
            uint64_t sum = 0;
            for (UINT32 y = 2; y < oh; y += 4) for (UINT32 x = 2; x < ow; x += 4) {   // every fourth dot each way
                const uint32_t c = now[(size_t)y * ow + x];
                const int r = c >> 16 & 255, g = c >> 8 & 255, b = c & 255;
                sum += (uint64_t)(r + g + b);
                seen++;
                if (before && before->w == ow && before->h == oh) {
                    const uint32_t o = before->px[(size_t)y * ow + x];
                    if (std::abs(r - (int)(o >> 16 & 255)) + std::abs(g - (int)(o >> 8 & 255)) + std::abs(b - (int)(o & 255)) > 60) diff++;
                }
            }
            st.mean = seen ? (double)sum / (double)seen / 3.0 : 0;
            st.changed = seen ? 100.0 * (double)diff / (double)seen : 0;
            st.blank = st.mean < 2.0;
            before = f;
            f->n = n;
            if (primary && !playing) {          // (a video file playing: its frames go there instead)
                clip.add(f);
                if (!rec.video(*f)) if (HWND hw = wnd) PostMessageW(hw, WM_APP, 4, 0);
            }
            const ULONGLONG t = GetTickCount64();
            {
                std::lock_guard<std::mutex> l(m);
                if (t - t0 >= 1000) { fps = (double)(n - n0) * 1000.0 / (double)(t - t0); t0 = t; n0 = n; }
                frame = f;
                last = st;
            }
            if (HWND hw = wnd; hw && primary) PostMessageW(hw, WM_APP, 2, 0);
        }
        rd.reset();
        src->Shutdown();
    }
};

static Capture cap;

// ---------------------------------------------------------------- playing a video file (MP4 and what Windows plays: H.264, HEVC...) with its sound
struct Player {
    std::mutex m;
    std::thread t;
    std::atomic<bool> quit{ false }, paused{ false }, ended{ false };
    std::atomic<int> step{ 0 };                 // paused: frames still to show (the next frame key)
    std::atomic<LONGLONG> seekTo{ -1 };         // 100 ns
    std::atomic<HWND> wnd{ nullptr };
    FrameP frame;                               // (these in the lock)
    std::wstring path;
    LONGLONG pos = 0, dur = 0;
    double shape = 0, fps = 0;
    LONGLONG first = -1;                        // the first frame's time (a file may start after 0)
    UINT32 w = 0, h = 0;
    std::atomic<bool> sound{ false };
    void start(const std::wstring& file) {
        stop();
        { std::lock_guard<std::mutex> l(m); path = file; frame.reset(); pos = dur = 0; shape = fps = 0; first = -1; w = h = 0; sound = false; }
        quit = false; paused = false; ended = false; step = 0; seekTo = -1;
        playing = true; snd.hold = true;
        t = std::thread([this] { CoInitializeEx(nullptr, COINIT_MULTITHREADED); run(); CoUninitialize(); });
    }
    void stop() {
        quit = true;
        if (t.joinable()) t.join();
        playing = false; snd.hold = false;
        std::lock_guard<std::mutex> l(m); frame.reset();
    }
    void tell(const std::wstring& s) { if (HWND hw = wnd) { auto* p = new std::wstring(s); if (!PostMessageW(hw, WM_APP, 5, (LPARAM)p)) delete p; } }
    LONGLONG at() { std::lock_guard<std::mutex> l(m); return pos; }
    LONGLONG frameLen() { std::lock_guard<std::mutex> l(m); return fps > 1 ? (LONGLONG)(1e7 / fps) : 200000; }
    void run() {
        std::wstring file;
        { std::lock_guard<std::mutex> l(m); file = path; }
        const std::wstring name = file.substr(file.find_last_of(L"\\/") + 1);
        Com<IMFAttributes> a;
        MFCreateAttributes(a.out(), 1);
        a->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
        Com<IMFSourceReader> rd;
        HRESULT hr = MFCreateSourceReaderFromURL(file.c_str(), a.p, rd.out());
        const DWORD V = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, A = (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM;
        Com<IMFMediaType> nat;
        if (SUCCEEDED(hr)) hr = rd->GetNativeMediaType(V, 0, nat.out());
        if (FAILED(hr)) { tell(fmt(L"Cannot play %ls (%08lX)", name.c_str(), (unsigned long)hr)); playing = false; snd.hold = false; return; }
        UINT32 nw = 0, nh = 0, pn = 1, pd = 1, fn = 0, fd = 1;
        MFGetAttributeSize(nat.p, MF_MT_FRAME_SIZE, &nw, &nh);
        if (FAILED(MFGetAttributeRatio(nat.p, MF_MT_PIXEL_ASPECT_RATIO, &pn, &pd)) || !pn || !pd) pn = pd = 1;
        MFGetAttributeRatio(nat.p, MF_MT_FRAME_RATE, &fn, &fd);
        MFVideoArea ar{};                       // the part to show (a decoder rounds the size up: 720 -> 736)
        UINT32 got = 0;
        if (FAILED(nat->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8*)&ar, sizeof ar, &got)) || ar.Area.cx <= 0) { ar.OffsetX.value = ar.OffsetY.value = 0; ar.Area.cx = (LONG)nw; ar.Area.cy = (LONG)nh; }
        Com<IMFMediaType> rgb;
        MFCreateMediaType(rgb.out());
        rgb->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video); rgb->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        MFSetAttributeSize(rgb.p, MF_MT_FRAME_SIZE, nw, nh);
        MFSetAttributeRatio(rgb.p, MF_MT_PIXEL_ASPECT_RATIO, pn, pd);   // (the same shape: else the reader squeezes it into square dots)
        hr = rd->SetCurrentMediaType(V, nullptr, rgb.p);
        if (FAILED(hr)) { tell(fmt(L"Windows cannot decode %ls (%08lX). HEVC needs Microsoft's HEVC Video Extensions.", name.c_str(), (unsigned long)hr)); playing = false; snd.hold = false; return; }
        Com<IMFMediaType> cur;
        UINT32 W = nw, H = nh;
        LONG stride = (LONG)nw * 4;
        if (SUCCEEDED(rd->GetCurrentMediaType(V, cur.out()))) { MFGetAttributeSize(cur.p, MF_MT_FRAME_SIZE, &W, &H); UINT32 st = 0; if (SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &st))) stride = (LONG)st; }
        const UINT32 ox = (UINT32)std::clamp<LONG>(ar.OffsetX.value, 0, (LONG)W - 1), oy = (UINT32)std::clamp<LONG>(ar.OffsetY.value, 0, (LONG)H - 1);
        const UINT32 vw = std::min<UINT32>((UINT32)ar.Area.cx, W - ox), vh = std::min<UINT32>((UINT32)ar.Area.cy, H - oy);
        // the sound: 16-bit PCM, two channels at 48 kHz (the reader converts), to the default speakers
        int ch = 0, hz = 0;
        Com<IAudioClient> co;
        Com<IAudioRenderClient> rc;
        UINT32 room = 0;
        {
            Com<IMFMediaType> pcm;
            MFCreateMediaType(pcm.out());
            pcm->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio); pcm->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            pcm->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16); pcm->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2); pcm->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
            pcm->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4); pcm->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 192000);
            Com<IMFMediaType> c;
            if (SUCCEEDED(rd->SetStreamSelection(A, TRUE)) && SUCCEEDED(rd->SetCurrentMediaType(A, nullptr, pcm.p)) && SUCCEEDED(rd->GetCurrentMediaType(A, c.out()))) {
                ch = (int)MFGetAttributeUINT32(c.p, MF_MT_AUDIO_NUM_CHANNELS, 0); hz = (int)MFGetAttributeUINT32(c.p, MF_MT_AUDIO_SAMPLES_PER_SECOND, 0);
            }
            Com<IMMDeviceEnumerator> en;
            Com<IMMDevice> out;
            WAVEFORMATEX fo = Sound::pcm(2, 48000);
            if (ch == 2 && hz == 48000 && SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(en.out()))) && SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, out.out()))
                && SUCCEEDED(out->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)co.out())) && SUCCEEDED(co->Initialize(AUDCLNT_SHAREMODE_SHARED, 0x80000000u | 0x08000000u, 2000000, 0, &fo, nullptr))
                && SUCCEEDED(co->GetService(__uuidof(IAudioRenderClient), (void**)rc.out())) && SUCCEEDED(co->GetBufferSize(&room))) {}
            else { co.reset(); rc.reset(); rd->SetStreamSelection(A, FALSE); }
        }
        LONGLONG len = 0;
        PROPVARIANT pv; PropVariantInit(&pv);
        if (SUCCEEDED(rd->GetPresentationAttribute((DWORD)MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &pv)) && pv.vt == VT_UI8) len = (LONGLONG)pv.uhVal.QuadPart;
        PropVariantClear(&pv);
        { std::lock_guard<std::mutex> l(m); dur = len; fps = fd && fn ? (double)fn / fd : 0; shape = (double)vw * pn / pd / vh; w = vw; h = vh; sound = co.p != nullptr; }
        std::deque<int16_t> q;
        bool was = false, show = true, vEnd = false;
        double c0 = nowS();
        LONGLONG base = 0, skipTo = -1, pts = 0;
        FrameP next;
        uint64_t n = 0;
        auto clock = [&] { return paused ? base : base + (LONGLONG)((nowS() - c0) * 1e7); };
        if (co) co->Start();
        timeBeginPeriod(1);                     // (frames on time to the millisecond)
        while (!quit) {
            if (paused != was) {                // paused or going again: the clock and the speakers with it
                if (paused) { base += (LONGLONG)((nowS() - c0) * 1e7); if (co) co->Stop(); }
                else { c0 = nowS(); if (co) co->Start(); }
                was = paused;
            }
            if (const LONGLONG s = seekTo.exchange(-1); s >= 0) {
                PROPVARIANT p; PropVariantInit(&p); p.vt = VT_I8; p.hVal.QuadPart = s;
                rd->SetCurrentPosition(GUID_NULL, p);
                q.clear();
                if (co) { co->Stop(); co->Reset(); if (!paused) co->Start(); }
                base = s; c0 = nowS(); skipTo = s; next.reset(); vEnd = false; ended = false; show = true;
            }
            if (co) {                           // the speakers kept a fifth of a second ahead
                UINT32 full = 0;
                if (SUCCEEDED(co->GetCurrentPadding(&full))) {
                    const UINT32 give = std::min<UINT32>(std::min<UINT32>(room, 48 * 200) > full ? std::min<UINT32>(room, 48 * 200) - full : 0, (UINT32)(q.size() / 2));
                    BYTE* p = nullptr;
                    if (give && !paused && SUCCEEDED(rc->GetBuffer(give, &p))) {
                        const int v = snd.mute ? 0 : snd.volume.load();
                        if (rec.on) { std::vector<int16_t> b(q.begin(), q.begin() + give * 2); rec.audio(b.data(), give); }   // (recording what plays)
                        for (UINT32 i = 0; i < give * 2; i++) ((int16_t*)p)[i] = (int16_t)std::clamp(q[i] * v / 100, -32768, 32767);
                        q.erase(q.begin(), q.begin() + give * 2);
                        rc->ReleaseBuffer(give, 0);
                    }
                }
            }
            if (!next && !vEnd && (!paused || step > 0 || show || skipTo >= 0) && q.size() < 2 * 48000) {
                DWORD si = 0, fl = 0;
                LONGLONG ts = 0;
                Com<IMFSample> sm;
                hr = rd->ReadSample((DWORD)MF_SOURCE_READER_ANY_STREAM, 0, &si, &fl, &ts, sm.out());
                if (FAILED(hr) || (fl & MF_SOURCE_READERF_ERROR)) { tell(fmt(L"The video stopped (%08lX)", (unsigned long)hr)); vEnd = true; }
                else if (fl & MF_SOURCE_READERF_ENDOFSTREAM) { if (si == 0 || !co) vEnd = true; else if (!sm) { /* the sound ended */ } }
                if (sm && !vEnd) {
                    Com<IMFMediaBuffer> mb;
                    BYTE* p = nullptr;
                    DWORD bytes = 0;
                    if (SUCCEEDED(sm->ConvertToContiguousBuffer(mb.out())) && SUCCEEDED(mb->Lock(&p, nullptr, &bytes))) {
                        Com<IMFMediaType> st;
                        bool video = true;
                        if (SUCCEEDED(rd->GetCurrentMediaType(si, st.out()))) { GUID g{}; st->GetGUID(MF_MT_MAJOR_TYPE, &g); video = g == MFMediaType_Video; }
                        if (!video) { if (skipTo < 0 || ts >= skipTo) q.insert(q.end(), (const int16_t*)p, (const int16_t*)p + bytes / 2); }
                        else if (skipTo >= 0 && ts + frameLen() / 2 < skipTo) {}   // (after a jump: from its keyframe up to the place)
                        else if (bytes >= (DWORD)std::labs(stride) * H) {
                            auto f = std::make_shared<Frame>();
                            f->w = vw; f->h = vh; f->px.resize((size_t)vw * vh); f->n = ++n;
                            for (UINT32 y = 0; y < vh; y++) {
                                const UINT32 sy = oy + y;
                                const uint32_t* s = (const uint32_t*)(p + (size_t)(stride < 0 ? H - 1 - sy : sy) * (size_t)std::labs(stride)) + ox;
                                for (UINT32 x = 0; x < vw; x++) f->px[(size_t)y * vw + x] = s[x] & 0xFFFFFFu;
                            }
                            next = f; pts = ts; skipTo = -1;
                        }
                        mb->Unlock();
                    }
                }
            }
            if (next && (paused ? step > 0 || show : pts <= clock() + 20000)) {   // its time come (or, paused: one frame on)
                if (show) show = false; else if (paused && step > 0) step--;   // (a jump's own frame first, then the steps)
                if (paused) { base = pts; }
                { std::lock_guard<std::mutex> l(m); frame = next; pos = pts; if (first < 0) first = pts; }
                clip.add(next);
                if (!rec.video(*next)) if (HWND hw = wnd) PostMessageW(hw, WM_APP, 4, 0);
                next.reset();
                if (HWND hw = wnd) PostMessageW(hw, WM_APP, 2, 0);
                continue;
            }
            if (vEnd && !next && !ended) { ended = true; if (!paused) paused = true; step = 0; tell(L"The end. Space plays it again, Esc goes back to the live picture."); }
            if (skipTo >= 0 && !next && !vEnd) continue;   // (after a jump: decoding up to the place, no waiting)
            Sleep(1);
        }
        if (co) co->Stop();
        timeEndPeriod(1);
    }
};
static Player play;
// ---------------------------------------------------------------- the scene: several devices on one canvas, drawn by the graphics card
struct Layer {
    std::wstring link, name;
    double x = 0, y = 0, w = 1, h = 1;          // on the canvas, as parts of its width and height
    int sharp = 0, vol = 100, mute = 0;         // sharp: each dot a square when enlarged; its sound in the mix
    int stretch = 0;                            // stretched to its box (else its own shape, centred in it)
};
struct Scene {
    std::mutex m;
    std::atomic<bool> on{ false };
    int cw = 1920, ch = 1080, fps = 50;
    uint32_t bg = 0x000000;
    std::vector<Layer> layers;                  // back to front
    std::vector<std::unique_ptr<Capture>> srcs; // one capture per device in it
    Capture* src(const std::wstring& link) { for (auto& c : srcs) if (c->wantLink == link) return c.get(); return nullptr; }
};
static Scene scene;
static double srcShape(UINT32 w, UINT32 h) {    // a picture's width over its height as seen (the TV sizes 4:3)
    if ((w == 720 || w == 1440) && (h == 576 || h == 480 || h == 288 || h == 240)) return 4.0 / 3;
    return h ? (double)w / h : 4.0 / 3;
}
struct Compositor {
    std::thread t;
    std::atomic<bool> quit{ false };
    std::mutex m;
    FrameP out;
    std::atomic<double> ms{ 0 };                // time to draw one frame
    std::wstring err;
    void start() { quit = false; t = std::thread([this] { CoInitializeEx(nullptr, COINIT_MULTITHREADED); run(); CoUninitialize(); }); }
    void stop() { quit = true; if (t.joinable()) t.join(); std::lock_guard<std::mutex> l(m); out.reset(); }
    void run() {
        Com<ID3D11Device> dev;
        Com<ID3D11DeviceContext> dc;
        HRESULT hr = E_FAIL;
        for (D3D_DRIVER_TYPE dt : { D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP })
            if (SUCCEEDED(hr = D3D11CreateDevice(nullptr, dt, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, dev.out(), nullptr, dc.out()))) break;
        Com<ID2D1Factory1> f;
        Com<IDXGIDevice> xd;
        Com<ID2D1Device> d2d;
        Com<ID2D1DeviceContext> g;
        if (SUCCEEDED(hr)) hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), nullptr, (void**)f.out());
        if (SUCCEEDED(hr)) hr = dev->QueryInterface(__uuidof(IDXGIDevice), (void**)xd.out());
        if (SUCCEEDED(hr)) hr = f->CreateDevice(xd.p, d2d.out());
        if (SUCCEEDED(hr)) hr = d2d->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, g.out());
        if (FAILED(hr)) { err = fmt(L"The scene cannot draw (%08lX)", (unsigned long)hr); return; }
        Com<IDWriteTextFormat> tf;
        Com<ID3D11Texture2D> tex, stage;
        Com<ID2D1Bitmap1> target;
        Com<ID2D1SolidColorBrush> grey, white;
        g->CreateSolidColorBrush(D2D1::ColorF(0x202024), grey.out());
        g->CreateSolidColorBrush(D2D1::ColorF(0xB0B0B8), white.out());
        struct Pic { const Frame* seen = nullptr; uint64_t n = 0; Com<ID2D1Bitmap1> bm; UINT32 w = 0, h = 0; };
        std::vector<std::pair<std::wstring, std::unique_ptr<Pic>>> pics;
        int W = 0, H = 0;
        uint64_t n = 0;
        std::vector<FrameP> pool;
        timeBeginPeriod(1);
        double next = nowS();
        while (!quit) {
            int cw, ch, fps; uint32_t bg;
            std::vector<Layer> ls;
            std::vector<std::pair<Layer, FrameP>> todo;
            {
                std::lock_guard<std::mutex> l(scene.m);
                cw = scene.cw; ch = scene.ch; fps = std::clamp(scene.fps, 1, 120); bg = scene.bg; ls = scene.layers;
                for (auto& y : ls) { FrameP fr; if (Capture* c = scene.src(y.link)) { std::lock_guard<std::mutex> lc(c->m); fr = c->frame; } todo.push_back({ y, fr }); }
            }
            const double now = nowS();
            if (now < next) { Sleep((DWORD)std::max(0.0, (next - now) * 1000 - 1)); while (nowS() < next) {} }
            next = std::max(next + 1.0 / fps, nowS() - 0.5 / fps);   // (fallen behind: from now)
            const double t0 = nowS();
            if (cw != W || ch != H || !tex) {     // the canvas: a texture drawn into, and its copy to read back
                W = cw; H = ch; tex.reset(); stage.reset(); target.reset(); g->SetTarget(nullptr);
                D3D11_TEXTURE2D_DESC d{};
                d.Width = (UINT)W; d.Height = (UINT)H; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_B8G8R8A8_UNORM; d.SampleDesc.Count = 1;
                d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                if (FAILED(dev->CreateTexture2D(&d, nullptr, tex.out()))) { err = L"The canvas is too big for the graphics card"; Sleep(500); continue; }
                d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                dev->CreateTexture2D(&d, nullptr, stage.out());
                Com<IDXGISurface> sf;
                tex->QueryInterface(__uuidof(IDXGISurface), (void**)sf.out());
                D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
                g->CreateBitmapFromDxgiSurface(sf.p, &bp, target.out());
                g->SetTarget(target.p);
                tf.reset();
                Com<IDWriteFactory> wf;
                if (SUCCEEDED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)wf.out())))
                    wf->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, std::max(12.f, H / 40.f), L"", tf.out());
                if (tf) { tf->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER); tf->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER); }
            }
            if (!target || !stage) { Sleep(100); continue; }
            g->BeginDraw();
            g->Clear(D2D1::ColorF(bg));
            for (auto& [y, fr] : todo) {
                const D2D1_RECT_F r = D2D1::RectF((float)(y.x * W), (float)(y.y * H), (float)((y.x + y.w) * W), (float)((y.y + y.h) * H));
                if (!fr || fr->w == 0) {        // nothing from it (yet): a grey box with its name
                    g->FillRectangle(r, grey.p);
                    if (tf) { const std::wstring t = y.name + L"\n(no picture)"; g->DrawText(t.c_str(), (UINT32)t.size(), tf.p, r, white.p); }
                    continue;
                }
                Pic* pc = nullptr;
                for (auto& [k, v] : pics) if (k == y.link) pc = v.get();
                if (!pc) { pics.push_back({ y.link, std::make_unique<Pic>() }); pc = pics.back().second.get(); }
                if (!pc->bm || pc->w != fr->w || pc->h != fr->h) {
                    pc->bm.reset();
                    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
                    g->CreateBitmap(D2D1::SizeU(fr->w, fr->h), nullptr, 0, &bp, pc->bm.out());
                    pc->w = fr->w; pc->h = fr->h; pc->seen = nullptr;
                }
                if (pc->bm && (pc->seen != fr.get() || pc->n != fr->n)) { pc->bm->CopyFromMemory(nullptr, fr->px.data(), fr->w * 4); pc->seen = fr.get(); pc->n = fr->n; }
                D2D1_RECT_F rr = r;
                if (!y.stretch) {               // its own shape, as big as fits, centred
                    const float a = (float)srcShape(fr->w, fr->h), bw = r.right - r.left, bh = r.bottom - r.top;
                    float w = bw, h = bw / a;
                    if (h > bh) { h = bh; w = bh * a; }
                    rr = D2D1::RectF(r.left + (bw - w) / 2, r.top + (bh - h) / 2, r.left + (bw + w) / 2, r.top + (bh + h) / 2);
                }
                if (pc->bm) g->DrawBitmap(pc->bm.p, rr, 1.f, y.sharp ? D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, nullptr, nullptr);
            }
            if (FAILED(g->EndDraw())) { tex.reset(); continue; }
            dc->CopyResource(stage.p, tex.p);
            D3D11_MAPPED_SUBRESOURCE mp{};
            if (FAILED(dc->Map(stage.p, 0, D3D11_MAP_READ, 0, &mp))) continue;
            FrameP fo;
            for (auto& p2 : pool) if (p2.use_count() == 1 && p2->w == (UINT32)W && p2->h == (UINT32)H) { fo = p2; break; }
            if (!fo) { fo = std::make_shared<Frame>(); fo->w = (UINT32)W; fo->h = (UINT32)H; fo->px.resize((size_t)W * H); pool.push_back(fo); if (pool.size() > 6) pool.erase(pool.begin()); }
            for (int yy = 0; yy < H; yy++) {
                const uint32_t* s = (const uint32_t*)((const BYTE*)mp.pData + (size_t)yy * mp.RowPitch);
                uint32_t* o = fo->px.data() + (size_t)yy * W;
                for (int x = 0; x < W; x++) o[x] = s[x] & 0xFFFFFFu;
            }
            dc->Unmap(stage.p, 0);
            fo->n = ++n;
            ms = (nowS() - t0) * 1000;
            { std::lock_guard<std::mutex> l(m); out = fo; }
            if (!playing) {
                clip.add(fo);
                if (!rec.video(*fo)) if (HWND hw = cap.wnd) PostMessageW(hw, WM_APP, 4, 0);
            }
            if (HWND hw = cap.wnd) PostMessageW(hw, WM_APP, 2, 0);
        }
        timeEndPeriod(1);
    }
};
static Compositor comp;

// ---------------------------------------------------------------- the scene's sound: every device's, mixed (each picture's volume and mute)
static bool findSoundIn(const std::wstring& usb, Com<IMMDevice>& in, bool& pairs) {   // the endpoint whose device is this USB ID's
    static const PROPERTYKEY whose = { { 0xb3f8fa53, 0x0004, 0x438e, { 0x90, 0x03, 0x51, 0xa4, 0x6e, 0x13, 0x9b, 0xfc } }, 2 };
    static const PROPERTYKEY devFormat = { { 0xf19f064d, 0x082c, 0x4e27, { 0xbc, 0x73, 0x68, 0x82, 0xa1, 0xbb, 0x8e, 0x4c } }, 0 };
    Com<IMMDeviceEnumerator> en;
    Com<IMMDeviceCollection> all;
    if (usb.empty() || FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(en.out()))) || FAILED(en->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, all.out()))) return false;
    UINT n = 0;
    all->GetCount(&n);
    for (UINT i = 0; i < n; i++) {
        Com<IMMDevice> d;
        Com<IPropertyStore> ps;
        if (FAILED(all->Item(i, d.out())) || FAILED(d->OpenPropertyStore(STGM_READ, ps.out()))) continue;
        PROPVARIANT v;
        PropVariantInit(&v);
        const bool mine = SUCCEEDED(ps->GetValue(whose, &v)) && v.vt == VT_LPWSTR && lower(v.pwszVal).find(usb) != std::wstring::npos;
        PropVariantClear(&v);
        if (!mine) continue;
        pairs = false;
        if (SUCCEEDED(ps->GetValue(devFormat, &v)) && v.vt == VT_BLOB && v.blob.cbSize >= sizeof(WAVEFORMATEX)) { auto* f = (const WAVEFORMATEX*)v.blob.pBlobData; pairs = f->nChannels == 1 && f->nSamplesPerSec == 96000; }
        PropVariantClear(&v);
        in.reset(); in.p = d.p; d.p = nullptr;
        return true;
    }
    return false;
}
struct SoundIn {                                // one device's sound, 48 kHz stereo, into a queue the mixer takes from
    std::thread t;
    std::atomic<bool> quit{ false }, running{ false };
    std::mutex m;
    std::deque<int16_t> q;
    std::wstring link, usb;
    void start() { t = std::thread([this] { CoInitializeEx(nullptr, COINIT_MULTITHREADED); while (!quit) { run(); running = false; for (int i = 0; i < 20 && !quit; i++) Sleep(50); } CoUninitialize(); }); }
    void stop() { quit = true; if (t.joinable()) t.join(); }
    void run() {
        Com<IMMDevice> in;
        bool pairs = false;
        if (!findSoundIn(usb, in, pairs)) return;
        Com<IAudioClient> ci;
        Com<IAudioCaptureClient> cc;
        WAVEFORMATEX fi = pairs ? Sound::pcm(1, 96000) : Sound::pcm(2, 48000);
        if (FAILED(in->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)ci.out())) || FAILED(ci->Initialize(AUDCLNT_SHAREMODE_SHARED, 0x80000000u | 0x08000000u, 1000000, 0, &fi, nullptr))
            || FAILED(ci->GetService(__uuidof(IAudioCaptureClient), (void**)cc.out()))) return;
        ci->Start();
        running = true;
        while (!quit) {
            UINT32 k = 0;
            HRESULT hr;
            while (SUCCEEDED(hr = cc->GetNextPacketSize(&k)) && k) {
                BYTE* p = nullptr; UINT32 fr = 0; DWORD f = 0;
                if (FAILED(hr = cc->GetBuffer(&p, &fr, &f, nullptr, nullptr))) break;
                const size_t ns = ((size_t)fr * fi.nChannels) & ~(size_t)1;
                std::lock_guard<std::mutex> l(m);
                if (f & AUDCLNT_BUFFERFLAGS_SILENT) q.insert(q.end(), ns, (int16_t)0); else q.insert(q.end(), (const int16_t*)p, (const int16_t*)p + ns);
                if (q.size() > 2 * 48 * 500) q.erase(q.begin(), q.end() - 2 * 48 * 40);   // (nobody taking it: half a second at the most)
                cc->ReleaseBuffer(fr);
            }
            if (FAILED(hr)) break;
            Sleep(5);
        }
        ci->Stop();
    }
};
struct Mixer {
    std::thread t;
    std::atomic<bool> quit{ false };
    std::atomic<float> peak{ 0 };
    std::mutex m;
    std::vector<std::unique_ptr<SoundIn>> ins;
    bool any() { std::lock_guard<std::mutex> l(m); for (auto& i : ins) if (i->running) return true; return false; }
    void sync(const std::vector<std::wstring>& links) {   // a sound input for each device in the scene
        std::vector<std::unique_ptr<SoundIn>> gone;
        {
            std::lock_guard<std::mutex> l(m);
            for (size_t i = 0; i < ins.size();) {
                if (std::find(links.begin(), links.end(), ins[i]->link) != links.end()) { i++; continue; }
                gone.push_back(std::move(ins[i])); ins.erase(ins.begin() + (long long)i);
            }
            for (auto& k : links) {
                bool have = false;
                for (auto& i : ins) have |= i->link == k;
                if (have) continue;
                auto s = std::make_unique<SoundIn>(); s->link = k; s->usb = usbId(k); s->start();
                ins.push_back(std::move(s));
            }
        }
        for (auto& g : gone) g->stop();
    }
    void start() { quit = false; t = std::thread([this] { CoInitializeEx(nullptr, COINIT_MULTITHREADED); run(); CoUninitialize(); }); }
    void stop() { quit = true; if (t.joinable()) t.join(); sync({}); }
    void run() {
        Com<IMMDeviceEnumerator> en;
        Com<IMMDevice> out;
        Com<IAudioClient> co;
        Com<IAudioRenderClient> rc;
        UINT32 room = 0;
        WAVEFORMATEX fo = Sound::pcm(2, 48000);
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(en.out()))) || FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, out.out()))
            || FAILED(out->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)co.out())) || FAILED(co->Initialize(AUDCLNT_SHAREMODE_SHARED, 0x80000000u | 0x08000000u, 1000000, 0, &fo, nullptr))
            || FAILED(co->GetService(__uuidof(IAudioRenderClient), (void**)rc.out())) || FAILED(co->GetBufferSize(&room))) return;
        co->Start();
        std::vector<int32_t> acc;
        std::vector<int16_t> mix;
        std::vector<char> primed;
        while (!quit) {
            UINT32 full = 0;
            if (FAILED(co->GetCurrentPadding(&full))) break;
            const UINT32 cap = std::min<UINT32>(room, 48 * 40), need = cap > full ? cap - full : 0;   // (40 ms ahead in the speakers)
            if (need < 480) { Sleep(4); continue; }
            acc.assign((size_t)need * 2, 0);
            bool sound = false;
            {
                std::vector<std::pair<std::wstring, int>> vols;   // each picture's volume (0: muted)
                { std::lock_guard<std::mutex> l(scene.m); for (auto& y : scene.layers) vols.push_back({ y.link, y.mute ? 0 : y.vol }); }
                std::lock_guard<std::mutex> l(m);
                primed.resize(ins.size(), 0);
                for (size_t k = 0; k < ins.size(); k++) {
                    SoundIn& s = *ins[k];
                    if (!s.running) { primed[k] = 0; continue; }
                    int v = 100;
                    for (auto& [lk, vv] : vols) if (lk == s.link) v = vv;
                    std::lock_guard<std::mutex> ls(s.m);
                    if (s.q.size() > 2 * 48 * 120) s.q.erase(s.q.begin(), s.q.end() - 2 * 48 * 40);   // (over 120 ms behind: back to 40)
                    if (!primed[k]) { if (s.q.size() >= 2 * 48 * 30) primed[k] = 1; else continue; }
                    const size_t take = std::min(s.q.size(), (size_t)need * 2);
                    for (size_t i = 0; i < take; i++) acc[i] += s.q[i] * v / 100;
                    s.q.erase(s.q.begin(), s.q.begin() + (long long)take);
                    if (take < (size_t)need * 2) primed[k] = 0;    // (ran dry: wait for 30 ms again)
                    sound = true;
                }
            }
            mix.resize(acc.size());
            int top = 0;
            for (size_t i = 0; i < acc.size(); i++) { mix[i] = (int16_t)std::clamp(acc[i], -32768, 32767); top = std::max(top, std::abs((int)mix[i])); }
            peak = std::max(peak * 0.9f, (float)top / 32768.f);
            if (sound && rec.on && !playing) rec.audio(mix.data(), need);
            BYTE* p = nullptr;
            if (SUCCEEDED(rc->GetBuffer(need, &p))) {
                const int v = snd.mute || playing ? 0 : snd.volume.load();
                for (size_t i = 0; i < mix.size(); i++) ((int16_t*)p)[i] = (int16_t)std::clamp(mix[i] * v / 100, -32768, 32767);
                rc->ReleaseBuffer(need, 0);
            }
        }
        co->Stop();
    }
};
static Mixer mixer;
static FrameP current() {
    if (playing) { std::lock_guard<std::mutex> l(play.m); return play.frame; }
    if (scene.on) { std::lock_guard<std::mutex> l(comp.m); return comp.out; }
    std::lock_guard<std::mutex> l(cap.m); return cap.frame;
}

// secs of it looked at: what moved between one frame and the next. (A still picture should not.)
static std::wstring inputText(const Input& i) {
    if (!i.known) return L"";
    if (!i.signal) return L"no signal";
    return fmt(L"%d x %d at %.2f Hz", i.w, i.h, i.hz);
}
static bool watch(int secs, const std::wstring& report, const std::wstring& worst) {
    const ULONGLONG end = GetTickCount64() + (ULONGLONG)secs * 1000;
    uint64_t seen = 0, frames = 0, blank = 0, moved = 0, jumps = 0;
    double top = 0, sum = 0, lo = 1e9, hi = 0;
    FrameP bad;
    while (GetTickCount64() < end) {
        FrameStats s;
        FrameP f;
        { std::lock_guard<std::mutex> l(cap.m); s = cap.last; f = cap.frame; }
        if (s.n == seen) { f.reset(); Sleep(2); continue; }
        if (s.n < seen) seen = 0;               // (the capture began again)
        if (seen && s.n > seen + 1) jumps += s.n - seen - 1;
        if (seen) {
            frames++;
            blank += s.blank; moved += s.changed > 0.5; sum += s.changed;
            if (s.changed > top) { top = s.changed; bad = f; }
            lo = std::min(lo, s.mean); hi = std::max(hi, s.mean);
        }
        seen = s.n;
    }
    std::wstring st;
    Mode md;
    Input in;
    { std::lock_guard<std::mutex> l(cap.m); st = cap.status; md = cap.mode; in = cap.input; }
    std::wstring r = st.empty() ? L"" : st + L"\n";
    if (in.known) r += L"input " + inputText(in) + L"\n";
    r += fmt(L"capture %ux%u %ls %.2f fps\n", md.w, md.h, subName(md.sub).c_str(), md.fps);
    r += fmt(L"frames looked at %llu in %d s (%llu missed by the watcher)\n", (unsigned long long)frames, secs, (unsigned long long)jumps);
    r += fmt(L"blank frames %llu\nframes that differ from the one before (over 0.5%% of the dots) %llu\n", (unsigned long long)blank, (unsigned long long)moved);
    r += fmt(L"most dots changed in one frame %.2f%%, on average %.3f%%\naverage brightness %.1f to %.1f of 255\n", top, frames ? sum / (double)frames : 0.0, frames ? lo : 0.0, hi);
    if (!worst.empty() && bad) savePng(worst, *bad);
    return saveText(report, r) && frames > 0;
}
static std::wstring deviceReport() {
    std::lock_guard<std::mutex> l(cap.m);
    std::wstring r;
    const Input& in = cap.input;
    if (in.known) r += L"input " + inputText(in) + (in.signal ? fmt(L", dot clock %.2f MHz, %d x %d in all", in.mhz, in.htotal, in.vtotal) : L"") + L"\n";
    r += fmt(L"sound %ls\n", snd.running ? L"playing" : L"not playing");
    for (auto& d : cap.devices) r += (d.link == cap.openLink ? L"* " : L"  ") + d.name + (isCapture(d) ? L"   (a capture device)" : L"") + L"\n";
    for (auto& x : cap.modes) r += fmt(L"    %ux%u %.2f fps %ls%ls\n", x.w, x.h, x.fps, subName(x.sub).c_str(), x.index == cap.mode.index ? L"   <- in use" : L"");
    return r + cap.status + L"\n";
}

// ---------------------------------------------------------------- settings
enum { SH_AUTO, SH_SENT, SH_43, SH_169, SH_1610, SH_54, SH_219, SH_STRETCH, SHAPES };
enum { Z_FIT, Z_WHOLE, Z_FILL, Z_ONE, ZOOMS };
struct Settings {
    int shape = SH_AUTO, zoom = Z_FIT, smooth = 1, crop = 0, rot = 0, fliph = 0, flipv = 0;
    int top = 0, bar = 1, ctl = 1, fit = 1, levels = 0, mute = 0, volume = 100;
    int wide = 100, tall = 100, cl = 0, cr = 0, ct = 0, cb = 0;      // %, and the hand crop in tenths of a %
    int bright = 0, contrast = 100, colour = 100, gamma = 100;
    int x = CW_USEDEFAULT, y = CW_USEDEFAULT, w = 1120, h = 860;
    int vcodec = 0, vrc = 0, vmbit = 10, vqual = 70, vspeed = 50, vkey = 2, vbf = -1, vprof = 2, vhw = 1, vscale = 1, vaudio = 3;   // video recording (EncOpt)
    int theme = 0;                              // 0 as Windows is set, 1 light, 2 dark
} set_;
static const struct { const wchar_t* name; int Settings::* v; int lo, hi; } SAVED[] = {
    { L"shape", &Settings::shape, 0, SHAPES - 1 }, { L"zoom", &Settings::zoom, 0, ZOOMS - 1 }, { L"smooth", &Settings::smooth, 0, 1 }, { L"crop", &Settings::crop, 0, 1 },
    { L"rotate", &Settings::rot, 0, 3 }, { L"fliph", &Settings::fliph, 0, 1 }, { L"flipv", &Settings::flipv, 0, 1 }, { L"top", &Settings::top, 0, 1 }, { L"bar", &Settings::bar, 0, 1 }, { L"controls", &Settings::ctl, 0, 1 },
    { L"fit", &Settings::fit, 0, 1 }, { L"levels", &Settings::levels, 0, 1 }, { L"mute", &Settings::mute, 0, 1 }, { L"volume", &Settings::volume, 0, 200 },
    { L"wide", &Settings::wide, 50, 150 }, { L"tall", &Settings::tall, 50, 150 }, { L"cropl", &Settings::cl, 0, 400 }, { L"cropr", &Settings::cr, 0, 400 },
    { L"cropt", &Settings::ct, 0, 400 }, { L"cropb", &Settings::cb, 0, 400 }, { L"brightness", &Settings::bright, -100, 100 }, { L"contrast", &Settings::contrast, 0, 200 },
    { L"colour", &Settings::colour, 0, 200 }, { L"gamma", &Settings::gamma, 40, 250 }, { L"x", &Settings::x, -32000, 32000 }, { L"y", &Settings::y, -32000, 32000 },
    { L"w", &Settings::w, 320, 16000 }, { L"h", &Settings::h, 240, 16000 },
    { L"codec", &Settings::vcodec, 0, 1 }, { L"ratecontrol", &Settings::vrc, 0, 3 }, { L"mbit", &Settings::vmbit, 1, 100 }, { L"quality", &Settings::vqual, 1, 100 },
    { L"speed", &Settings::vspeed, 0, 100 }, { L"keyframe", &Settings::vkey, 0, 10 }, { L"bframes", &Settings::vbf, -1, 3 }, { L"profile", &Settings::vprof, 0, 2 },
    { L"hardware", &Settings::vhw, 0, 1 }, { L"enlarge", &Settings::vscale, 1, 4 }, { L"audio", &Settings::vaudio, 0, 3 },
    { L"theme", &Settings::theme, 0, 2 } };
static HWND wnd, adj;
static bool full, frozen;
static FrameP still;
static WINDOWPLACEMENT placed = { sizeof placed, 0, 0, {}, {}, {} };
static std::wstring note;
static ULONGLONG noteUntil, mouseAt;
static RECT autoBox;                        // the picture without its black borders, in the frame's dots
static uint64_t autoAt;
static double chg[30];                      // the last frames' changes
static double recAt;

static void load() {
    for (auto& s : SAVED) {
        const int d = set_.*s.v, v = (int)GetPrivateProfileIntW(L"viewer", s.name, d, ini.c_str());
        set_.*s.v = v == d ? d : std::clamp(v, s.lo, s.hi);
    }
    wchar_t b[600];
    GetPrivateProfileStringW(L"input", L"device", L"", b, 600, ini.c_str()); cap.wantLink = b;
    cap.follow = GetPrivateProfileIntW(L"input", L"follow", 1, ini.c_str()) != 0;
    cap.wantW = GetPrivateProfileIntW(L"input", L"w", 1280, ini.c_str()); cap.wantH = GetPrivateProfileIntW(L"input", L"h", 720, ini.c_str());
    cap.wantFps = GetPrivateProfileIntW(L"input", L"fps100", 0, ini.c_str()) / 100.0;
    GetPrivateProfileStringW(L"input", L"kind", L"", b, 600, ini.c_str());
    cap.wantSub = !wcscmp(b, L"YUY2") ? MFVideoFormat_YUY2 : !wcscmp(b, L"NV12") ? MFVideoFormat_NV12 : MFVideoFormat_MJPG;
    snd.mute = set_.mute != 0; snd.volume = set_.volume;
}
static void save() {
    for (auto& s : SAVED) if (!((s.v == &Settings::x || s.v == &Settings::y) && set_.*s.v == CW_USEDEFAULT)) WritePrivateProfileStringW(L"viewer", s.name, fmt(L"%d", set_.*s.v).c_str(), ini.c_str());
    std::lock_guard<std::mutex> l(cap.m);
    auto wr = [](const wchar_t* k, const std::wstring& v) { WritePrivateProfileStringW(L"input", k, v.c_str(), ini.c_str()); };
    wr(L"device", cap.wantLink); wr(L"follow", cap.follow ? L"1" : L"0"); wr(L"w", fmt(L"%u", cap.wantW)); wr(L"h", fmt(L"%u", cap.wantH));
    wr(L"fps100", fmt(L"%d", (int)std::lround(cap.wantFps * 100))); wr(L"kind", subName(cap.wantSub));
}
static void say(const std::wstring& s, int ms = 2500) { note = s; noteUntil = GetTickCount64() + (ULONGLONG)ms; InvalidateRect(wnd, nullptr, FALSE); }

// ---------------------------------------------------------------- light or dark, as Windows is set
// The picture, its buttons and the status line are always dark. This is for the rest: the title bar (DWM), the menus
// (uxtheme's functions 133-136 by number: Windows has no named ones for a desktop program), the menu bar (its two
// drawing messages, not documented either) and the settings windows. Where one is missing that part stays light.
static bool dark;
static const COLORREF DK_BACK = RGB(0x20, 0x20, 0x24), DK_TEXT = RGB(0xF0, 0xF0, 0xF0), DK_GREY = RGB(0x88, 0x88, 0x90), DK_HOT = RGB(0x3A, 0x3A, 0x42), DK_LINE = RGB(0x60, 0x60, 0x68);
static HBRUSH darkBrush() { static HBRUSH b = CreateSolidBrush(DK_BACK); return b; }
static void fill(HDC dc, const RECT& r, COLORREF c) { SetDCBrushColor(dc, c); FillRect(dc, &r, (HBRUSH)GetStockObject(DC_BRUSH)); }
static bool windowsDark() {
    HIGHCONTRASTW hc = { sizeof hc, 0, nullptr };
    if (SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof hc, &hc, 0) && (hc.dwFlags & HCF_HIGHCONTRASTON)) return false;   // (its own colours)
    DWORD v = 1, n = sizeof v;
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &v, &n);
    return v == 0;
}
static FARPROC uxFn(int ordinal) {              // (these numbers since Windows 10 1903)
    static const HMODULE ux = [] {
        OSVERSIONINFOW v{}; v.dwOSVersionInfoSize = sizeof v;
        if (const HMODULE nt = GetModuleHandleW(L"ntdll.dll")) if (const FARPROC f = GetProcAddress(nt, "RtlGetVersion")) ((LONG(WINAPI*)(OSVERSIONINFOW*))(void*)f)(&v);
        return v.dwBuildNumber >= 18362 ? LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32) : nullptr;
    }();
    return ux ? GetProcAddress(ux, MAKEINTRESOURCEA(ordinal)) : nullptr;
}
static BOOL CALLBACK themeChild(HWND k, LPARAM) {
    wchar_t c[40] = L"";
    GetClassNameW(k, c, 40);
    if (const FARPROC f = uxFn(133)) ((bool(WINAPI*)(HWND, bool))(void*)f)(k, dark);
    const bool combo = !_wcsicmp(c, L"ComboBox");
    SetWindowTheme(k, !dark || !_wcsicmp(c, TRACKBAR_CLASSW) ? nullptr : combo ? L"DarkMode_CFD" : L"DarkMode_Explorer", nullptr);
    if (combo) {                                // (its list is a window of its own: the scroll bar)
        COMBOBOXINFO ci{}; ci.cbSize = sizeof ci;
        if (GetComboBoxInfo(k, &ci) && ci.hwndList) SetWindowTheme(ci.hwndList, dark ? L"DarkMode_Explorer" : nullptr, nullptr);
    }
    return TRUE;
}
static void themeWindow(HWND h) {
    const BOOL on = dark;
    if (FAILED(DwmSetWindowAttribute(h, 20, &on, sizeof on))) DwmSetWindowAttribute(h, 19, &on, sizeof on);   // (immersive dark mode; 19 before Windows 10 2004)
    if (const FARPROC f = uxFn(133)) ((bool(WINAPI*)(HWND, bool))(void*)f)(h, dark);
    EnumChildWindows(h, themeChild, 0);
}
static BOOL CALLBACK themeAgain(HWND h, LPARAM) {
    themeWindow(h);
    SetWindowPos(h, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    RedrawWindow(h, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN);
    return TRUE;
}
static void reopenLists();
static void readTheme() {                       // at the start, and whenever Windows' setting changes
    const bool was = dark;
    dark = set_.theme == 2 || (set_.theme == 0 && windowsDark());
    if (const FARPROC f = uxFn(135)) ((int(WINAPI*)(int))(void*)f)(set_.theme == 0 ? 1 : dark ? 2 : 3);   // (as Windows, always dark, always light)
    if (const FARPROC f = uxFn(136)) ((void(WINAPI*)())(void*)f)();
    EnumThreadWindows(GetCurrentThreadId(), themeAgain, 0);
    if (was != dark) reopenLists();
}
// a label greyed out: by its colour (one that is disabled Windows writes twice, a dot apart, on dark)
static void greyLabel(HWND k, bool on) { if (on) RemovePropW(k, L"grey"); else SetPropW(k, L"grey", (HANDLE)1); InvalidateRect(k, nullptr, TRUE); }
// a settings window's messages: true when this answered it
static bool themed(HWND h, UINT m, WPARAM w, LPARAM l, LRESULT& r) {
    if (m == WM_CREATE) { themeWindow(h); return false; }
    const bool grey = m == WM_CTLCOLORSTATIC && GetPropW((HWND)l, L"grey");
    if (!dark) {
        if (!grey) return false;
        SetTextColor((HDC)w, GetSysColor(COLOR_GRAYTEXT)); SetBkColor((HDC)w, GetSysColor(COLOR_BTNFACE)); r = (LRESULT)GetSysColorBrush(COLOR_BTNFACE);
        return true;
    }
    switch (m) {
    case WM_ERASEBKGND: { RECT c; GetClientRect(h, &c); FillRect((HDC)w, &c, darkBrush()); r = 1; return true; }
    case WM_CTLCOLORSTATIC: case WM_CTLCOLORBTN: case WM_CTLCOLORLISTBOX: case WM_CTLCOLOREDIT:
        SetTextColor((HDC)w, grey ? DK_GREY : DK_TEXT); SetBkColor((HDC)w, DK_BACK); r = (LRESULT)darkBrush(); return true;
    case WM_NOTIFY: {
        const NMHDR* n = (const NMHDR*)l;
        if (n->code != (UINT)NM_CUSTOMDRAW) return false;
        const NMCUSTOMDRAW* cd = (const NMCUSTOMDRAW*)l;
        wchar_t c[40] = L"";
        GetClassNameW(n->hwndFrom, c, 40);
        if (!_wcsicmp(c, TRACKBAR_CLASSW)) {    // a slider's groove (white by itself)
            if (cd->dwDrawStage == CDDS_PREPAINT) { r = CDRF_NOTIFYITEMDRAW; return true; }
            if (cd->dwDrawStage == CDDS_ITEMPREPAINT && cd->dwItemSpec == TBCD_CHANNEL) { fill(cd->hdc, cd->rc, DK_LINE); r = CDRF_SKIPDEFAULT; return true; }
            return false;
        }
        if (_wcsicmp(c, L"Button") || (GetWindowLongW(n->hwndFrom, GWL_STYLE) & BS_TYPEMASK) != BS_AUTOCHECKBOX || cd->dwDrawStage != CDDS_PREPAINT) return false;
        const HTHEME t = OpenThemeData(n->hwndFrom, L"Button");   // a tick box: Windows writes its text black
        if (!t) return false;
        const bool on = SendMessageW(n->hwndFrom, BM_GETCHECK, 0, 0) == BST_CHECKED, off = !IsWindowEnabled(n->hwndFrom);
        const int st = (on ? CBS_CHECKEDNORMAL : CBS_UNCHECKEDNORMAL) + (off ? 3 : cd->uItemState & CDIS_SELECTED ? 2 : cd->uItemState & CDIS_HOT ? 1 : 0);
        RECT a = cd->rc;
        FillRect(cd->hdc, &a, darkBrush());
        SIZE z = { 13, 13 };
        GetThemePartSize(t, cd->hdc, BP_CHECKBOX, st, nullptr, TS_DRAW, &z);
        RECT b = { a.left, a.top + (a.bottom - a.top - z.cy) / 2, a.left + z.cx, 0 };
        b.bottom = b.top + z.cy;
        DrawThemeBackground(t, cd->hdc, BP_CHECKBOX, st, &b, nullptr);
        CloseThemeData(t);
        wchar_t s[100] = L"";
        GetWindowTextW(n->hwndFrom, s, 100);
        a.left = b.right + z.cx / 4;
        SetBkMode(cd->hdc, TRANSPARENT); SetTextColor(cd->hdc, off ? DK_GREY : DK_TEXT);
        DrawTextW(cd->hdc, s, -1, &a, DT_SINGLELINE | DT_VCENTER);
        if (cd->uItemState & CDIS_FOCUS) { RECT f = a; DrawTextW(cd->hdc, s, -1, &f, DT_SINGLELINE | DT_CALCRECT); f.top = a.top; f.bottom = a.bottom; f.left--; f.right++; DrawFocusRect(cd->hdc, &f); }
        r = CDRF_SKIPDEFAULT;
        return true;
    }
    }
    return false;
}
// the main window's menu bar: Windows asks for its background and each of its words with these
#define WM_UAHDRAWMENU 0x0091
#define WM_UAHDRAWMENUITEM 0x0092
struct UahMenu { HMENU menu; HDC dc; DWORD flags; };
struct UahItem { DRAWITEMSTRUCT dis; UahMenu um; int pos; };
static bool themedBar(HWND h, UINT m, WPARAM w, LPARAM l, LRESULT& r) {
    if (!dark) return false;
    if (m == WM_UAHDRAWMENU) {
        MENUBARINFO mb{}; mb.cbSize = sizeof mb;
        RECT f;
        if (!GetMenuBarInfo(h, OBJID_MENU, 0, &mb) || !GetWindowRect(h, &f)) return false;
        RECT b = mb.rcBar;
        OffsetRect(&b, -f.left, -f.top);
        FillRect(((const UahMenu*)l)->dc, &b, darkBrush());
        r = 0; return true;
    }
    if (m == WM_UAHDRAWMENUITEM) {
        UahItem* u = (UahItem*)l;
        wchar_t s[80] = L"";
        MENUITEMINFOW mi{}; mi.cbSize = sizeof mi; mi.fMask = MIIM_STRING; mi.dwTypeData = s; mi.cch = 79;
        GetMenuItemInfoW(u->um.menu, (UINT)u->pos, TRUE, &mi);
        const UINT st = u->dis.itemState;
        fill(u->um.dc, u->dis.rcItem, st & (ODS_HOTLIGHT | ODS_SELECTED) ? DK_HOT : DK_BACK);
        const HTHEME t = OpenThemeData(h, L"Menu");
        DTTOPTS o{}; o.dwSize = sizeof o; o.dwFlags = DTT_TEXTCOLOR; o.crText = st & (ODS_GRAYED | ODS_DISABLED | ODS_INACTIVE) ? DK_GREY : DK_TEXT;
        const DWORD fl = DT_CENTER | DT_SINGLELINE | DT_VCENTER | (st & ODS_NOACCEL ? DT_HIDEPREFIX : 0);
        if (t) { DrawThemeTextEx(t, u->um.dc, MENU_BARITEM, MBI_NORMAL, s, -1, fl, &u->dis.rcItem, &o); CloseThemeData(t); }
        r = 0; return true;
    }
    if ((m == WM_NCPAINT || m == WM_NCACTIVATE) && GetMenu(h)) {   // (and the light line under it)
        r = DefWindowProcW(h, m, w, l);
        RECT c, f;
        GetClientRect(h, &c); MapWindowPoints(h, nullptr, (POINT*)&c, 2); GetWindowRect(h, &f);
        OffsetRect(&c, -f.left, -f.top);
        c.bottom = c.top; c.top--;
        if (const HDC dc = GetWindowDC(h)) { FillRect(dc, &c, darkBrush()); ReleaseDC(h, dc); }
        return true;
    }
    return false;
}

// ---------------------------------------------------------------- the picture's shape
// What is not black, looked for a few times a second. It grows at once; it shrinks when the smaller box
// has held for a second and a half (a dark scene is not a border). -> the box changed
static bool findBorders(const Frame& f, bool now = false) {
    static UINT32 fw, fh;
    static RECT sum;                            // everything lit since `since`
    static ULONGLONG since;
    RECT b = { (LONG)f.w, (LONG)f.h, 0, 0 };
    for (UINT32 y = 0; y < f.h; y += 2) for (UINT32 x = 0; x < f.w; x += 2) {
        const uint32_t c = f.px[(size_t)y * f.w + x];
        if ((c >> 16 & 255) + (c >> 8 & 255) + (c & 255) < 72) continue;
        b.left = std::min<LONG>(b.left, (LONG)x); b.right = std::max<LONG>(b.right, (LONG)x + 2);
        b.top = std::min<LONG>(b.top, (LONG)y); b.bottom = std::max<LONG>(b.bottom, (LONG)y + 2);
    }
    auto join = [](RECT& a, const RECT& r) { a.left = std::min(a.left, r.left); a.top = std::min(a.top, r.top); a.right = std::max(a.right, r.right); a.bottom = std::max(a.bottom, r.bottom); };
    if (b.right <= b.left) return false;        // (all black: as it was)
    const ULONGLONG t = GetTickCount64();
    const RECT was = autoBox;
    if (now || f.w != fw || f.h != fh || autoBox.right == 0) { fw = f.w; fh = f.h; autoBox = sum = b; since = t; }
    else {
        join(autoBox, b); join(sum, b);
        if (t - since > 1500) { autoBox = sum; sum = b; since = t; }
    }
    return memcmp(&was, &autoBox, sizeof was) != 0;
}
// The whole picture's width over its height. By itself: the input's own (or the capture's) with square
// dots, except the TV sizes 720 x 576 / 480 (and their double widths), which are 4:3
static double wholeShape(double w, double h) {
    switch (set_.shape) {
    case SH_43: return 4.0 / 3; case SH_169: return 16.0 / 9; case SH_1610: return 1.6; case SH_54: return 1.25; case SH_219: return 64.0 / 27; case SH_SENT: return w / h;
    }
    if (playing) { std::lock_guard<std::mutex> l(play.m); if (play.shape > 0) return play.shape; }
    else if (scene.on) return w / h;
    Input i;
    { std::lock_guard<std::mutex> l(cap.m); i = cap.input; }
    if (i.known && i.signal && i.w) { w = i.w; h = i.h; }
    if ((w == 720 || w == 1440) && (h == 576 || h == 480 || h == 288 || h == 240)) return 4.0 / 3;
    return w / h;
}
static D2D1_RECT_F sourceRect(UINT32 w, UINT32 h) {
    D2D1_RECT_F r = D2D1::RectF(w * set_.cl / 1000.f, h * set_.ct / 1000.f, w * (1 - set_.cr / 1000.f), h * (1 - set_.cb / 1000.f));
    if (set_.crop && autoBox.right - autoBox.left > (LONG)w / 4 && autoBox.bottom - autoBox.top > (LONG)h / 4) {
        r.left = std::max(r.left, (float)autoBox.left); r.right = std::min(r.right, (float)autoBox.right);
        r.top = std::max(r.top, (float)autoBox.top); r.bottom = std::min(r.bottom, (float)autoBox.bottom);
    }
    if (r.right - r.left < 16 || r.bottom - r.top < 16) r = D2D1::RectF(0, 0, (float)w, (float)h);
    return r;
}
// the part shown: its width over its height on the screen (a crop keeps the dots' shape; but
// with a shape chosen by name, the part shown has that shape: what was cropped away doesn't count)
static double shownShape(const Frame& f) {
    const D2D1_RECT_F s = sourceRect(f.w, f.h);
    if (set_.shape != SH_AUTO && set_.shape != SH_SENT) return wholeShape(f.w, f.h) * set_.wide / set_.tall;
    const double dot = wholeShape(f.w, f.h) * f.h / f.w;
    return (s.right - s.left) * dot / (s.bottom - s.top) * set_.wide / set_.tall;
}

// ---------------------------------------------------------------- drawing (Direct2D and DirectWrite: the window, or a file)
static Com<ID2D1Factory> d2;
static Com<IDWriteFactory> dw;
static Com<ID2D1HwndRenderTarget> rt;
static Com<ID2D1Bitmap> bmp;
static bool neutral() { return !set_.bright && set_.contrast == 100 && set_.colour == 100 && set_.gamma == 100 && !set_.levels; }
static const uint32_t* coloured(const Frame& f) {   // the frame's dots through the colour settings
    static std::vector<uint32_t> out;
    if (neutral()) return f.px.data();
    uint8_t lv[256];
    for (int i = 0; i < 256; i++) {
        double v = set_.levels ? (i - 16) / 219.0 : i / 255.0;
        v = std::pow(std::clamp(v, 0.0, 1.0), 100.0 / set_.gamma);
        v = (v - 0.5) * set_.contrast / 100.0 + 0.5 + set_.bright / 200.0;
        lv[i] = (uint8_t)std::lround(std::clamp(v, 0.0, 1.0) * 255);
    }
    out.resize(f.px.size());
    const int k = set_.colour * 256 / 100;
    for (size_t i = 0; i < out.size(); i++) {
        const uint32_t q = f.px[i];
        int r = lv[q >> 16 & 255], g = lv[q >> 8 & 255], b = lv[q & 255];
        if (k != 256) {
            const int y = (r * 54 + g * 183 + b * 19) >> 8;
            r = std::clamp(y + ((r - y) * k >> 8), 0, 255); g = std::clamp(y + ((g - y) * k >> 8), 0, 255); b = std::clamp(y + ((b - y) * k >> 8), 0, 255);
        }
        out[i] = (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
    }
    return out.data();
}
static int dpi() { return (int)GetDpiForWindow(wnd); }
static int statusHeight() { return set_.bar && !full ? MulDiv(24, dpi(), 96) : 0; }
static int ctlHeight() { return set_.ctl ? MulDiv(40, dpi(), 96) : 0; }
static int barHeight() { return statusHeight() + (full ? 0 : ctlHeight()); }   // (the room under the picture)
static bool ctlShown() { return set_.ctl && (!full || GetTickCount64() - mouseAt < 2500); }
static void words(ID2D1RenderTarget* t, const std::wstring& s, D2D1_RECT_F r, uint32_t rgb, DWRITE_TEXT_ALIGNMENT al, float px, DWRITE_WORD_WRAPPING wrap = DWRITE_WORD_WRAPPING_NO_WRAP) {
    Com<IDWriteTextFormat> tf;
    Com<ID2D1SolidColorBrush> b;
    if (s.empty() || FAILED(dw->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, px, L"", tf.out()))) return;
    tf->SetTextAlignment(al); tf->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER); tf->SetWordWrapping(wrap);
    t->CreateSolidColorBrush(D2D1::ColorF(rgb), b.out());
    t->DrawText(s.c_str(), (UINT32)s.size(), tf.p, r, b.p, D2D1_DRAW_TEXT_OPTIONS_CLIP);
}
static void box(ID2D1RenderTarget* t, D2D1_RECT_F r, uint32_t rgb, float a = 1, float round = 0) {
    Com<ID2D1SolidColorBrush> b;
    t->CreateSolidColorBrush(D2D1::ColorF(rgb, a), b.out());
    if (round > 0) t->FillRoundedRectangle(D2D1::RoundedRect(r, round, round), b.p); else t->FillRectangle(r, b.p);
}
static const wchar_t* const HELP =
    L"S  save a screenshot\nCtrl+C  copy the picture\nR  record a video / stop     Shift+R  video settings\nG  a GIF / stop     Space  freeze\n"
    L"P  play a video (or drop it on the window): Space pause, . / , a frame on / back,\n    arrows 5 s (Shift 1 s, Ctrl 1 min), Home the start, Esc back to live\n\n"
    L"1  shape by itself     2  4:3     3  16:9     4  as sent     5  stretched\nZ  fit / whole steps / fill / actual size\n"
    L"B  crop black borders\nM  smooth or sharp\nO  turn     H / V  flip\nA  adjust colours, size, crop\n\n"
    L"F11 or double click  full screen\nW  window to fit the picture\nT  always on top\nI  status line     K  buttons\n\n"
    L"N  sound on / off     + / -  louder / quieter\nF  follow the input     D  device settings (size, flips, camera)\n"
    L"Q  scene: several devices on one canvas     E  edit its layout (drag, corners, Delete, arrows)\nRight click  the menu (on a scene picture: its own)     F1  this list";
static bool helpOn;
enum { ID_LAYOUT = 4100, ID_CANVAS = 4110, ID_RATE = 4120, ID_BG = 4130, ID_ADDDEV = 4200 };
enum { ID_DEV = 1000, ID_MODE = 2000, ID_SHAPE = 3100, ID_ZOOM = 3120, ID_AUTO = 3200, ID_FOLLOW, ID_SMOOTH, ID_CROP, ID_TOP, ID_BAR, ID_LEVELS, ID_ADJ, ID_SHOT, ID_SHOTV, ID_COPY,
       ID_REC, ID_GIF, ID_FREEZE, ID_FOLDER, ID_FULL, ID_SIZE, ID_FIT, ID_ROT, ID_FLIPH, ID_FLIPV, ID_MUTE, ID_LOUDER, ID_QUIETER, ID_HELP, ID_ABOUT, ID_NEUTRAL, ID_VIDEO, ID_PLAY, ID_PAUSE, ID_STOPPLAY, ID_NEXTF, ID_PREVF, ID_BACK5, ID_FWD5, ID_HOME, ID_CTL, ID_VOLPOP, ID_DEVSET,
       ID_SCENE, ID_EDIT, ID_ADDMENU, ID_LAYMENU, ID_LDEV, ID_LFRONT, ID_LBACK, ID_LFIT, ID_LFILL, ID_LSHARP, ID_LSTRETCH, ID_LMUTE, ID_LVOLUP, ID_LVOLDN, ID_LREMOVE, ID_EXIT = 3300, ID_RESET, ID_VDEF };
// the buttons: drawn with the picture, found again by the mouse
static bool editing;                            // the scene's pictures moved and sized with the mouse
static int sel = -1, menuLayer = -1;            // the picture chosen; the one a menu is for
static D2D1_RECT_F viewPic, viewSrc;            // where the frame was drawn in the window, and which part of it
static bool viewPlain;                          // (not turned or flipped: the mouse can be mapped onto the canvas)
struct Btn { D2D1_RECT_F r; int id; std::wstring icon, tip; bool text, red, lit = false; };
static std::vector<Btn> btns;
static D2D1_RECT_F tline;                       // the timeline (a video playing)
static POINT hover = { -1, -1 };
static bool dragging;
static bool volOpen, volDrag;                   // the volume pop-up: its slider dragged
static D2D1_RECT_F volPanel, volTrack, volMute, volBtn;
static void setVolume(int v) { set_.volume = std::clamp(v, 0, 200); snd.volume = set_.volume; if (set_.mute) { set_.mute = 0; snd.mute = false; } }
static void volumeAt(float y) {                 // the slider: top 200%, bottom 0, 100% in the middle
    const float k = std::clamp((volTrack.bottom - y) / (volTrack.bottom - volTrack.top), 0.f, 1.f);
    int v = (int)std::lround(k * 200);
    if (std::abs(v - 100) <= 3) v = 100;        // (it catches at 100%)
    setVolume(v);
}
static void icon(ID2D1RenderTarget* t, const std::wstring& s, D2D1_RECT_F r, uint32_t rgb, float px, bool text) {
    Com<IDWriteTextFormat> tf;
    Com<ID2D1SolidColorBrush> b;
    if (FAILED(dw->CreateTextFormat(text ? L"Segoe UI" : L"Segoe MDL2 Assets", nullptr, text ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, px, L"", tf.out()))) return;
    tf->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER); tf->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    t->CreateSolidColorBrush(D2D1::ColorF(rgb), b.out());
    t->DrawText(s.c_str(), (UINT32)s.size(), tf.p, r, b.p);
}
static void drawButtons(ID2D1RenderTarget* t, int W, int H, int y0, float u) {
    (void)H;
    const float bh = (float)ctlHeight(), y = (float)y0, bw = 40 * u, gap = 2 * u;
    box(t, D2D1::RectF(0, y, (float)W, y + bh), 0x17171A, full ? 0.85f : 1.f);
    btns.clear();
    float x = 6 * u;
    auto add = [&](int id, const wchar_t* ic, const std::wstring& tip, bool text = false, bool red = false, float wide = 0) {
        btns.push_back({ D2D1::RectF(x, y + 4 * u, x + (wide ? wide : bw), y + bh - 4 * u), id, ic, tip, text, red });
        x += (wide ? wide : bw) + gap;
    };
    const bool rc = rec.on;
    if (playing) {
        add(ID_HOME, L"\uE892", L"The start (Home)");
        add(ID_BACK5, L"-5s", L"5 s back (Left; Shift 1 s, Ctrl 1 min)", true);
        add(ID_PREVF, L"\uE76B", L"The frame before (,)");
        add(ID_PAUSE, play.paused ? L"\uE768" : L"\uE769", play.paused ? L"Play (Space)" : L"Pause (Space)");
        add(ID_NEXTF, L"\uE76C", L"The next frame (.)");
        add(ID_FWD5, L"+5s", L"5 s on (Right; Shift 1 s, Ctrl 1 min)", true);
        add(ID_STOPPLAY, L"\uE71A", L"Stop: back to the live picture (Esc)");
    } else if (scene.on) {
        add(ID_SCENE, L"\uE7F4", L"Scene: on. Click for the single device view (Q)"); btns.back().lit = true;
        add(ID_EDIT, L"\uE70F", editing ? L"Stop editing the layout (E)" : L"Edit the layout: move and size the pictures (E)"); btns.back().lit = editing;
        add(ID_ADDMENU, L"\uE710", L"Add a device to the scene");
        add(ID_LAYMENU, L"\uE8A9", L"Quick layouts, canvas size and rate");
        add(ID_LDEV, L"\uE9E9", L"Device settings of the chosen picture (right click a picture for more)");
        add(ID_SHOT, L"\uE722", L"Save a screenshot (S)");
        add(ID_PLAY, L"\uE8E5", L"Play a video (P)");
    } else {
        add(ID_SCENE, L"\uE7F4", L"Scene: several devices on one canvas, recorded as one (Q)");
        add(ID_PLAY, L"\uE8E5", L"Play a video (P), or drop one on the window");
        add(ID_SHOT, L"\uE722", L"Save a screenshot (S)");
        add(ID_FREEZE, frozen ? L"\uE768" : L"\uE769", frozen ? L"Go on (Space)" : L"Freeze (Space)");
        add(ID_DEVSET, L"\uE9E9", L"Device settings: picture size, flips, camera controls (D)");
    }
    // on the right: record and its settings (and, playing, another video)
    const float rw = 4 * bw + 3 * gap + (rc ? 40 * u : 0);
    float xr = (float)W - 6 * u - rw;
    const float keep = x;
    x = xr;
    add(ID_REC, rc ? L"\uE71A" : L"", rc ? L"Stop recording (R)" : playing ? L"Record what plays, with the video settings (R)" : L"Record a video with the video settings (R)", false, true, rc ? bw + 40 * u : 0);
    add(ID_VOLPOP, set_.mute || !set_.volume ? L"\uE74F" : set_.volume < 50 ? L"\uE993" : set_.volume < 120 ? L"\uE994" : L"\uE995",
        set_.mute ? L"Muted: click for the volume (N turns it on)" : fmt(L"Volume %d%%: click for the slider, or the mouse wheel", set_.volume));
    volBtn = btns.back().r;
    add(ID_VIDEO, L"\uE713", L"Video settings: H.264 or HEVC, quality... (Shift+R)");
    if (playing) add(ID_PLAY, L"\uE8E5", L"Play another video (P)"); else add(ID_GIF, L"GIF", clip.on ? L"Stop and save the GIF (G)" : L"Record a GIF (G)", true, clip.on);
    tline = D2D1::RectF(0, 0, 0, 0);
    if (playing) {                              // the timeline between: where it is, click or drag to go there
        LONGLONG ps, du;
        { std::lock_guard<std::mutex> l(play.m); ps = play.pos; du = play.dur; }
        const float tx0 = keep + 10 * u, tx1 = xr - 120 * u;
        if (tx1 - tx0 > 60 * u && du > 0) {
            tline = D2D1::RectF(tx0, y + 8 * u, tx1, y + bh - 8 * u);
            const float my = y + bh / 2, k = (float)std::clamp((double)ps / (double)du, 0.0, 1.0), kx = tx0 + (tx1 - tx0) * k;
            box(t, D2D1::RectF(tx0, my - 2 * u, tx1, my + 2 * u), 0x3A3A42, 1, 2 * u);
            box(t, D2D1::RectF(tx0, my - 2 * u, kx, my + 2 * u), 0x4F8EF7, 1, 2 * u);
            Com<ID2D1SolidColorBrush> b;
            t->CreateSolidColorBrush(D2D1::ColorF(0xFFFFFF), b.out());
            t->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kx, my), 6 * u, 6 * u), b.p);
            auto tm = [](LONGLONG v) { const int s = (int)(v / 10000000); return fmt(L"%d:%02d", s / 60, s % 60); };
            words(t, tm(ps) + L" / " + tm(du), D2D1::RectF(tx1 + 8 * u, y, xr - 4 * u, y + bh), 0xD2D2D7, DWRITE_TEXT_ALIGNMENT_LEADING, 12.5f * u);
        }
    }
    const Btn* tipFor = nullptr;
    for (auto& b : btns) {
        const bool over = hover.x >= b.r.left && hover.x < b.r.right && hover.y >= b.r.top && hover.y < b.r.bottom;
        if (b.lit) box(t, b.r, 0x2D4A7A, 1, 5 * u);
        if (over) { box(t, b.r, b.lit ? 0x3D5E96 : 0x34343C, 1, 5 * u); tipFor = &b; }
        if (b.id == ID_REC) {                   // a red dot; recording: a square and the time
            Com<ID2D1SolidColorBrush> br;
            t->CreateSolidColorBrush(D2D1::ColorF(0xE53935), br.out());
            const float cx = b.r.left + bw / 2, cy = (b.r.top + b.r.bottom) / 2;
            if (rc) {
                t->FillRectangle(D2D1::RectF(cx - 6 * u, cy - 6 * u, cx + 6 * u, cy + 6 * u), br.p);
                const int s = (int)(nowS() - recAt);
                words(t, fmt(L"%d:%02d", s / 60, s % 60), D2D1::RectF(b.r.left + bw - 4 * u, b.r.top, b.r.right, b.r.bottom), 0xFF8A80, DWRITE_TEXT_ALIGNMENT_LEADING, 13 * u);
            } else t->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 7 * u, 7 * u), br.p);
            continue;
        }
        icon(t, b.icon, b.r, b.red ? 0xFF8A80 : 0xE6E6EA, b.text ? 12.5f * u : 16 * u, b.text);
    }
    if (tipFor && tipFor->id == ID_VOLPOP && volOpen) tipFor = nullptr;
    volPanel = volTrack = volMute = D2D1::RectF(0, 0, 0, 0);
    if (volOpen) {                              // the volume pop-up, above its button
        const float pw = 48 * u, ph = 190 * u, cx = (volBtn.left + volBtn.right) / 2;
        volPanel = D2D1::RectF(cx - pw / 2, y - ph - 4 * u, cx + pw / 2, y - 4 * u);
        box(t, volPanel, 0x1E1E23, 0.96f, 6 * u);
        words(t, set_.mute ? std::wstring(L"off") : fmt(L"%d%%", set_.volume), D2D1::RectF(volPanel.left, volPanel.top + 4 * u, volPanel.right, volPanel.top + 26 * u), 0xFFFFFF, DWRITE_TEXT_ALIGNMENT_CENTER, 12.5f * u);
        volTrack = D2D1::RectF(cx - 12 * u, volPanel.top + 34 * u, cx + 12 * u, volPanel.bottom - 40 * u);
        const float k = set_.volume / 200.f, ky = volTrack.bottom - (volTrack.bottom - volTrack.top) * k, mid = (volTrack.top + volTrack.bottom) / 2;
        box(t, D2D1::RectF(cx - 2 * u, volTrack.top, cx + 2 * u, volTrack.bottom), 0x3A3A42, 1, 2 * u);
        box(t, D2D1::RectF(cx - 2 * u, ky, cx + 2 * u, volTrack.bottom), set_.mute ? 0x6B6B73 : 0x4F8EF7, 1, 2 * u);
        box(t, D2D1::RectF(cx - 7 * u, mid - 0.5f * u, cx - 4 * u, mid + 0.5f * u), 0x8A8A92);   // (100%)
        Com<ID2D1SolidColorBrush> b;
        t->CreateSolidColorBrush(D2D1::ColorF(0xFFFFFF), b.out());
        t->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, ky), 6 * u, 6 * u), b.p);
        volMute = D2D1::RectF(volPanel.left + 6 * u, volPanel.bottom - 34 * u, volPanel.right - 6 * u, volPanel.bottom - 6 * u);
        const bool over = hover.x >= volMute.left && hover.x < volMute.right && hover.y >= volMute.top && hover.y < volMute.bottom;
        if (over) box(t, volMute, 0x34343C, 1, 5 * u);
        icon(t, set_.mute ? L"\uE74F" : L"\uE767", volMute, set_.mute ? 0xFF8A80 : 0xE6E6EA, 15 * u, false);
    }
    if (tipFor) {                               // what the button under the mouse does
        const float tw = std::min(380 * u, (float)W - 12 * u), th = 26 * u;
        float tx = std::clamp(tipFor->r.left, 6 * u, (float)W - tw - 6 * u);
        if (tipFor->r.left > (float)W / 2) tx = std::max(6 * u, tipFor->r.right - tw);
        const D2D1_RECT_F r = D2D1::RectF(tx, y - th - 6 * u, tx + tw, y - 6 * u);
        Com<IDWriteTextFormat> tf;
        box(t, r, 0x000000, 0.8f, 5 * u);
        words(t, tipFor->tip, D2D1::RectF(r.left + 10 * u, r.top, r.right - 10 * u, r.bottom), 0xFFFFFF, tipFor->r.left > (float)W / 2 ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_LEADING, 12.5f * u);
    }
}
static void seekAt(int x) {                     // the timeline, clicked or dragged
    LONGLONG du;
    { std::lock_guard<std::mutex> l(play.m); du = play.dur; }
    if (tline.right <= tline.left || du <= 0) return;
    const double k = std::clamp((x - tline.left) / (tline.right - tline.left), 0.f, 1.f);
    play.seekTo = (LONGLONG)(k * (double)du);
    { std::lock_guard<std::mutex> l(play.m); play.pos = play.seekTo; }   // (the knob follows at once)
}
static void drawAll(ID2D1RenderTarget* t, Com<ID2D1Bitmap>& bm, int W, int H, int bh, bool extras) {
    t->BeginDraw();
    t->SetTransform(D2D1::Matrix3x2F::Identity());
    t->Clear(D2D1::ColorF(0, 0, 0));
    const float u = (float)dpi() / 96.f;
    const FrameP f = frozen && still ? still : current();
    std::wstring st;
    FrameStats fs;
    Mode md;
    Input in;
    double fps;
    { std::lock_guard<std::mutex> l(cap.m); st = cap.status; fs = cap.last; md = cap.mode; fps = cap.fps; in = cap.input; }
    const bool lost = in.known && !in.signal;
    if (f && (playing || scene.on || ((st.empty() || frozen) && !(lost && !frozen)))) {
        if (bm) { auto s = bm->GetPixelSize(); if (s.width != f->w || s.height != f->h) bm.reset(); }
        if (!bm) t->CreateBitmap(D2D1::SizeU(f->w, f->h), D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE)), bm.out());
        if (bm) {
            bm->CopyFromMemory(nullptr, coloured(*f), f->w * 4);
            const D2D1_RECT_F s = sourceRect(f->w, f->h);
            const float vw = (float)W, vh = (float)(H - bh);
            const float cw = set_.rot & 1 ? vh : vw, ch = set_.rot & 1 ? vw : vh;   // (the room, as the picture lies before it is turned)
            float w = cw, h = ch;
            if (set_.shape != SH_STRETCH) {
                const double a = shownShape(*f);
                const double sh = s.bottom - s.top;
                if (set_.zoom == Z_FILL ? cw / ch < a : cw / ch > a) w = (float)(ch * a); else h = (float)(cw / a);
                if (set_.zoom == Z_ONE || (set_.zoom == Z_WHOLE && h >= sh)) {
                    const double k = set_.zoom == Z_ONE ? 1 : std::floor(h / sh);
                    h = (float)(sh * k); w = (float)(h * a);
                }
            }
            w = std::round(w); h = std::round(h);
            const float x = std::floor((vw - w) / 2), y = std::floor((vh - h) / 2);
            const D2D1_POINT_2F c = D2D1::Point2F(x + w / 2, y + h / 2);
            t->PushAxisAlignedClip(D2D1::RectF(0, 0, vw, vh), D2D1_ANTIALIAS_MODE_ALIASED);
            t->SetTransform(D2D1::Matrix3x2F::Scale(set_.fliph ? -1.f : 1.f, set_.flipv ? -1.f : 1.f, c) * D2D1::Matrix3x2F::Rotation(90.f * (float)set_.rot, c));
            t->DrawBitmap(bm.p, D2D1::RectF(x, y, x + w, y + h), 1.f, set_.smooth ? D2D1_BITMAP_INTERPOLATION_MODE_LINEAR : D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR, s);
            if (extras) { viewPic = D2D1::RectF(x, y, x + w, y + h); viewSrc = s; viewPlain = !set_.rot && !set_.fliph && !set_.flipv; }
            t->SetTransform(D2D1::Matrix3x2F::Identity());
            t->PopAxisAlignedClip();
        }
    }
    if (extras) {
        static uint64_t seen;
        static int at;
        if (fs.n != seen) { seen = fs.n; chg[at++ % 30] = fs.changed; }
        const float tx = 12.5f * u;
        if (scene.on && !playing && editing && viewPlain && f) {
            std::lock_guard<std::mutex> ls(scene.m);
            Com<ID2D1SolidColorBrush> b;
            t->CreateSolidColorBrush(D2D1::ColorF(0xFFFFFF), b.out());
            const float kx = (viewPic.right - viewPic.left) / (viewSrc.right - viewSrc.left), ky = (viewPic.bottom - viewPic.top) / (viewSrc.bottom - viewSrc.top);
            for (int i = 0; i < (int)scene.layers.size(); i++) {
                const Layer& y = scene.layers[(size_t)i];
                const D2D1_RECT_F r = D2D1::RectF(viewPic.left + ((float)(y.x * scene.cw) - viewSrc.left) * kx, viewPic.top + ((float)(y.y * scene.ch) - viewSrc.top) * ky,
                                                  viewPic.left + ((float)((y.x + y.w) * scene.cw) - viewSrc.left) * kx, viewPic.top + ((float)((y.y + y.h) * scene.ch) - viewSrc.top) * ky);
                const bool on = i == sel;
                b->SetColor(D2D1::ColorF(on ? 0x4F8EF7 : 0xFFFFFF, on ? 1.f : 0.6f));
                t->DrawRectangle(r, b.p, on ? 2.5f * u : 1.f * u);
                box(t, D2D1::RectF(r.left, r.top, std::min(r.right, r.left + 230 * u), r.top + 20 * u), on ? 0x4F8EF7 : 0x000000, 0.75f);
                words(t, y.name, D2D1::RectF(r.left + 5 * u, r.top, std::min(r.right, r.left + 228 * u), r.top + 20 * u), 0xFFFFFF, DWRITE_TEXT_ALIGNMENT_LEADING, 12 * u);
                if (on) for (int k = 0; k < 4; k++) {   // the corners
                    const float cx = k & 1 ? r.right : r.left, cy = k & 2 ? r.bottom : r.top;
                    box(t, D2D1::RectF(cx - 5 * u, cy - 5 * u, cx + 5 * u, cy + 5 * u), 0xFFFFFF);
                    b->SetColor(D2D1::ColorF(0x4F8EF7)); t->DrawRectangle(D2D1::RectF(cx - 5 * u, cy - 5 * u, cx + 5 * u, cy + 5 * u), b.p, 1.5f * u);
                }
            }
        }
        if (ctlShown()) drawButtons(t, W, H, H - statusHeight() - ctlHeight(), u);
        if (statusHeight()) {
            const float y = (float)(H - statusHeight()), pad = 10 * u;
            box(t, D2D1::RectF(0, y, (float)W, (float)H), 0x202024);
            double top = 0;
            for (double v : chg) top = std::max(top, v);
            std::wstring l, r;
            if (in.known) l = L"In: " + inputText(in) + L"     ";
            if (st.empty()) l += fmt(L"Capture: %u x %u %ls, %.1f a second     ", md.w, md.h, subName(md.sub).c_str(), fps);
            if (scene.on) {
                std::lock_guard<std::mutex> ls(scene.m);
                l = fmt(L"Scene %d x %d, %d a second: %d pictures     drawing %.1f ms a frame", scene.cw, scene.ch, scene.fps, (int)scene.layers.size(), comp.ms.load());
                if (editing) l += L"     editing: drag to move, corners to size (Shift: any shape), right click for more";
                int ns = 0;
                { std::lock_guard<std::mutex> lm(mixer.m); for (auto& i : mixer.ins) ns += i->running; }
                r = ns ? fmt(L"%ls%d sound%ls mixed", mixer.peak > 0.002f ? L"♪  " : L"", ns, ns == 1 ? L"" : L"s") : L"no sound";
            }
            if (st.empty() && !lost && !scene.on) r = frozen ? L"frozen" : fs.blank ? L"black picture" : top < 0.5 ? L"still" : fmt(L"moving (%.0f%%)", top);
            if (playing) {
                std::wstring nm; LONGLONG ps, du; double fr; UINT32 pw, ph;
                LONGLONG f0;
                { std::lock_guard<std::mutex> lk(play.m); nm = play.path.substr(play.path.find_last_of(L"\\/") + 1); ps = play.pos; du = play.dur; fr = play.fps; pw = play.w; ph = play.h; f0 = std::max<LONGLONG>(play.first, 0); }
                auto tm = [](LONGLONG v) { const double s = v / 1e7; return fmt(L"%d:%05.2f", (int)(s / 60), std::fmod(s, 60.0)); };
                l = fmt(L"▶ %ls     %ls / %ls     frame %lld     %u x %u", nm.c_str(), tm(ps).c_str(), tm(du).c_str(), fr > 0 ? (long long)std::llround((ps - f0) / 1e7 * fr) + 1 : 0LL, pw, ph);
                r = std::wstring(play.sound ? L"♪     " : L"") + (play.ended ? L"the end" : play.paused ? L"paused" : L"playing");
            }
            if (set_.mute) r = L"muted     " + r; else if (snd.running && snd.peak > 0.002f) r = L"♪     " + r;
            const float rw = 190 * u;
            words(t, l, D2D1::RectF(pad, y, std::max(pad, (float)W - rw), (float)H), 0xD2D2D7, DWRITE_TEXT_ALIGNMENT_LEADING, tx);
            words(t, r, D2D1::RectF(std::max(pad, (float)W - rw), y, (float)W - pad, (float)H), 0xA0A0A8, DWRITE_TEXT_ALIGNMENT_TRAILING, tx);
        }
        if ((rec.on && !ctlShown()) || (clip.on && clip.gif)) {
            const int s = (int)(nowS() - (rec.on ? recAt : clip.t0));
            const D2D1_RECT_F r = D2D1::RectF(12 * u, 12 * u, 112 * u, 38 * u);
            box(t, r, 0x000000, 0.65f, 6 * u);
            Com<ID2D1SolidColorBrush> b;
            t->CreateSolidColorBrush(D2D1::ColorF(0xE53935), b.out());
            t->FillEllipse(D2D1::Ellipse(D2D1::Point2F(26 * u, 25 * u), 5 * u, 5 * u), b.p);
            words(t, fmt(L"%d:%02d", s / 60, s % 60), D2D1::RectF(38 * u, 12 * u, 108 * u, 38 * u), 0xFFFFFF, DWRITE_TEXT_ALIGNMENT_LEADING, 14 * u);
        }
        const bool brief = GetTickCount64() < noteUntil;
        std::wstring mid = brief ? note : playing ? L"" : scene.on ? (comp.err.empty() ? L"" : comp.err) : !st.empty() && !frozen ? st : lost && !frozen ? L"No signal at the HDMI input" : L"";
        if (!mid.empty() || helpOn) {
            const bool hl = helpOn && !brief;
            const float w = std::min((hl ? 620.f : 520.f) * u, (float)W - 20), h = hl ? std::min(430 * u, (float)(H - bh) - 10) : 64 * u;
            const float x = ((float)W - w) / 2, y = brief ? (float)(H - bh) - h - 24 * u : ((float)(H - bh) - h) / 2;
            box(t, D2D1::RectF(x, y, x + w, y + h), 0x18181C, 0.9f, 8 * u);
            words(t, hl ? HELP : mid, D2D1::RectF(x + 24 * u, y + 6 * u, x + w - 24 * u, y + h - 6 * u), 0xFFFFFF, hl ? DWRITE_TEXT_ALIGNMENT_LEADING : DWRITE_TEXT_ALIGNMENT_CENTER, 14 * u, DWRITE_WORD_WRAPPING_WRAP);
        }
    }
}
static void paint() {
    RECT c;
    GetClientRect(wnd, &c);
    if (!rt) {
        auto p = D2D1::RenderTargetProperties();
        p.dpiX = p.dpiY = 96;
        bmp.reset();
        d2->CreateHwndRenderTarget(p, D2D1::HwndRenderTargetProperties(wnd, D2D1::SizeU((UINT32)c.right, (UINT32)c.bottom)), rt.out());
    }
    if (rt && c.right > 0 && c.bottom > 0) {
        const D2D1_SIZE_U sz = rt->GetPixelSize();
        if (sz.width != (UINT32)c.right || sz.height != (UINT32)c.bottom) rt->Resize(D2D1::SizeU((UINT32)c.right, (UINT32)c.bottom));
        drawAll(rt.p, bmp, c.right, c.bottom, barHeight(), true);
        if (rt->EndDraw() == (HRESULT)D2DERR_RECREATE_TARGET) { bmp.reset(); rt.reset(); }
    }
    ValidateRect(wnd, nullptr);
}
// The view drawn into a frame: as the window shows it (extras: the status line and messages too)
static bool viewFrame(Frame& out, int W, int H, bool extras) {
    Com<IWICImagingFactory> w;
    Com<IWICBitmap> b;
    Com<ID2D1RenderTarget> t;
    Com<ID2D1Bitmap> bm;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(w.out()))) ||
        FAILED(w->CreateBitmap((UINT)W, (UINT)H, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, b.out()))) return false;
    auto p = D2D1::RenderTargetProperties();
    p.dpiX = p.dpiY = 96;
    if (FAILED(d2->CreateWicBitmapRenderTarget(b.p, p, t.out()))) return false;
    drawAll(t.p, bm, W, H, extras ? barHeight() : 0, extras);
    if (FAILED(t->EndDraw())) return false;
    out.w = (UINT32)W; out.h = (UINT32)H; out.px.resize((size_t)W * (size_t)H);
    return SUCCEEDED(b->CopyPixels(nullptr, (UINT)W * 4, (UINT)out.px.size() * 4, (BYTE*)out.px.data()));
}

// ---------------------------------------------------------------- what the menus do
static void fitWindow(bool asked = false) {
    if (!asked && set_.zoom == Z_FILL) return;   // (the window as it is, the picture filling it)
    if (full || IsZoomed(wnd) || IsIconic(wnd) || set_.shape == SH_STRETCH) return;
    const FrameP f = current();
    double a = f ? shownShape(*f) : 4.0 / 3;
    if (set_.rot & 1) a = 1 / a;
    RECT c, w;
    GetClientRect(wnd, &c); GetWindowRect(wnd, &w);
    MONITORINFO mi = { sizeof mi, {}, {}, 0 };
    GetMonitorInfoW(MonitorFromWindow(wnd, MONITOR_DEFAULTTONEAREST), &mi);
    const int fx = (w.right - w.left) - c.right, fy = (w.bottom - w.top) - c.bottom + barHeight();
    int h = c.bottom - barHeight(), nw = (int)std::lround(h * a);
    const int mw = mi.rcWork.right - mi.rcWork.left - fx, mh = mi.rcWork.bottom - mi.rcWork.top - fy;
    if (nw > mw) { nw = mw; h = (int)std::lround(nw / a); }
    if (h > mh) { h = mh; nw = (int)std::lround(h * a); }
    int x = w.left, y = w.top;                  // (kept on the monitor it is on)
    x = std::max<int>(mi.rcWork.left, std::min<int>(x, mi.rcWork.right - nw - fx)); y = std::max<int>(mi.rcWork.top, std::min<int>(y, mi.rcWork.bottom - h - fy));
    SetWindowPos(wnd, nullptr, x, y, nw + fx, h + fy, SWP_NOZORDER | SWP_NOACTIVATE);
}
// ---------------------------------------------------------------- the scene: switched on and off, its pictures, kept in hdmiview.ini
static HWND devw;                               // (the Device settings window, below)
static Capture* devFor;
static void record(bool sizeChanged = false);
static void sceneSave() {
    std::lock_guard<std::mutex> l(scene.m);
    const wchar_t* S = L"scene";
    WritePrivateProfileSectionW(S, L"\0", ini.c_str());     // (emptied, then written whole)
    auto wr = [&](const std::wstring& k, const std::wstring& v) { WritePrivateProfileStringW(S, k.c_str(), v.c_str(), ini.c_str()); };
    wr(L"on", scene.on ? L"1" : L"0"); wr(L"w", fmt(L"%d", scene.cw)); wr(L"h", fmt(L"%d", scene.ch)); wr(L"fps", fmt(L"%d", scene.fps)); wr(L"bg", fmt(L"%06X", scene.bg));
    wr(L"count", fmt(L"%d", (int)scene.layers.size()));
    for (size_t i = 0; i < scene.layers.size(); i++) {
        const Layer& y = scene.layers[i];
        wr(fmt(L"l%d", (int)i), fmt(L"%.5f|%.5f|%.5f|%.5f|%d|%d|%d|", y.x, y.y, y.w, y.h, y.sharp | y.stretch << 1, y.vol, y.mute) + y.name + L"|" + y.link);
    }
}
static void sceneLoad() {
    const wchar_t* S = L"scene";
    std::lock_guard<std::mutex> l(scene.m);
    scene.cw = std::clamp((int)GetPrivateProfileIntW(S, L"w", 1920, ini.c_str()), 160, 4096) & ~1;
    scene.ch = std::clamp((int)GetPrivateProfileIntW(S, L"h", 1080, ini.c_str()), 120, 2304) & ~1;
    scene.fps = std::clamp((int)GetPrivateProfileIntW(S, L"fps", 50, ini.c_str()), 5, 120);
    wchar_t b[2048];
    GetPrivateProfileStringW(S, L"bg", L"000000", b, 64, ini.c_str()); scene.bg = (uint32_t)wcstoul(b, nullptr, 16);
    const int n = (int)GetPrivateProfileIntW(S, L"count", 0, ini.c_str());
    scene.layers.clear();
    for (int i = 0; i < n && i < 16; i++) {
        GetPrivateProfileStringW(S, fmt(L"l%d", i).c_str(), L"", b, 2048, ini.c_str());
        std::vector<std::wstring> a(1);
        for (const wchar_t* c = b; *c; c++) if (*c == L'|' && a.size() < 9) a.emplace_back(); else a.back() += *c;
        if (a.size() < 9 || a[8].empty()) continue;
        Layer y;
        y.x = _wtof(a[0].c_str()); y.y = _wtof(a[1].c_str()); y.w = _wtof(a[2].c_str()); y.h = _wtof(a[3].c_str());
        y.sharp = _wtoi(a[4].c_str()) & 1; y.stretch = _wtoi(a[4].c_str()) >> 1 & 1; y.vol = _wtoi(a[5].c_str()); y.mute = _wtoi(a[6].c_str()); y.name = a[7]; y.link = a[8];
        if (y.w > 0.01 && y.h > 0.01) scene.layers.push_back(y);
    }
}
static void sceneSources() {                    // a capture for each device in the scene, none for those gone
    std::vector<std::unique_ptr<Capture>> stop;
    {
        std::lock_guard<std::mutex> l(scene.m);
        for (auto& y : scene.layers) if (!scene.src(y.link)) {
            auto c = std::make_unique<Capture>();
            c->primary = false; c->wantLink = y.link; c->wnd = cap.wnd.load();
            c->start();
            scene.srcs.push_back(std::move(c));
        }
        for (size_t i = 0; i < scene.srcs.size();) {
            bool used = false;
            for (auto& y : scene.layers) used |= y.link == scene.srcs[i]->wantLink;
            if (used) { i++; continue; }
            stop.push_back(std::move(scene.srcs[i])); scene.srcs.erase(scene.srcs.begin() + (long long)i);
        }
    }
    for (auto& c : stop) { if (devFor == c.get() && devw) DestroyWindow(devw); c->stop(); }
    std::vector<std::wstring> links;
    { std::lock_guard<std::mutex> l(scene.m); for (auto& y : scene.layers) links.push_back(y.link); }
    if (scene.on) mixer.sync(links);
}
static double layerShape(const Layer& y) {      // (in the lock) its device's picture: width over height
    if (Capture* c = scene.src(y.link)) { std::lock_guard<std::mutex> l(c->m); if (c->frame) return srcShape(c->frame->w, c->frame->h); }
    return 16.0 / 9;
}
static void fitIn(Layer& y, double x0, double y0, double w0, double h0, double a) {   // its shape, as big as fits in the box, centred
    const double cw = scene.cw, ch = scene.ch, bw = w0 * cw, bh = h0 * ch;
    double w = bw, h = bw / a;
    if (h > bh) { h = bh; w = bh * a; }
    y.w = w / cw; y.h = h / ch; y.x = x0 + (w0 - y.w) / 2; y.y = y0 + (h0 - y.h) / 2;
}
static void quickLayout(int k) {                // 0 picture in picture, 1 side by side, 2 one big and a column, 3 a grid
    std::lock_guard<std::mutex> l(scene.m);
    auto& L = scene.layers;
    const int n = (int)L.size();
    if (!n) return;
    std::vector<double> a;
    for (auto& y : L) a.push_back(layerShape(y));
    if (k == 0 || n == 1) {
        fitIn(L[0], 0, 0, 1, 1, a[0]);
        for (int i = 1; i < n; i++) fitIn(L[(size_t)i], 0.73, 0.03 + (i - 1) * 0.27, 0.25, 0.25, a[(size_t)i]);
    } else if (k == 1) {
        for (int i = 0; i < n; i++) fitIn(L[(size_t)i], (double)i / n, 0, 1.0 / n, 1, a[(size_t)i]);
    } else if (k == 2) {
        fitIn(L[0], 0, 0, 0.72, 1, a[0]);
        for (int i = 1; i < n; i++) fitIn(L[(size_t)i], 0.72, (double)(i - 1) / (n - 1), 0.28, 1.0 / (n - 1), a[(size_t)i]);
    } else {
        const int c = (int)std::ceil(std::sqrt((double)n)), r = (n + c - 1) / c;
        for (int i = 0; i < n; i++) fitIn(L[(size_t)i], (double)(i % c) / c, (double)(i / c) / r, 1.0 / c, 1.0 / r, a[(size_t)i]);
    }
}
static void addLayer(const Device& d) {
    {
        std::lock_guard<std::mutex> l(scene.m);
        for (auto& y : scene.layers) if (y.link == d.link) return;
        Layer y; y.link = d.link; y.name = d.name;
        fitIn(y, 0.25, 0.25, 0.5, 0.5, isCapture(d) ? 4.0 / 3 : 16.0 / 9);
        scene.layers.push_back(y);
        sel = (int)scene.layers.size() - 1;
    }
    sceneSources(); sceneSave();
}
static void removeLayer(int i) {
    { std::lock_guard<std::mutex> l(scene.m); if (i < 0 || i >= (int)scene.layers.size()) return; scene.layers.erase(scene.layers.begin() + i); }
    sel = -1; sceneSources(); sceneSave();
}
static void sceneOn(bool on) {
    if (on == scene.on) return;
    if (rec.on) record();
    if (on) {
        if (devw) DestroyWindow(devw);
        cap.stop(); snd.set(L"");
        bool empty;
        { std::lock_guard<std::mutex> l(scene.m); empty = scene.layers.empty(); }
        if (empty) {                            // the first time: every device there is, one big and the others beside it
            for (auto& d : listDevices()) { std::lock_guard<std::mutex> l(scene.m); Layer y; y.link = d.link; y.name = d.name; if (isCapture(d)) scene.layers.insert(scene.layers.begin(), y); else scene.layers.push_back(y); }
            quickLayout(2);
        }
        scene.on = true;
        mixer.start();
        sceneSources();
        comp.start();
        say(L"Scene: E edits the layout, Q goes back to one device", 4000);
    } else {
        comp.stop();
        mixer.stop();
        { std::lock_guard<std::mutex> l(scene.m); scene.on = false; }
        std::vector<std::unique_ptr<Capture>> old;
        { std::lock_guard<std::mutex> l(scene.m); old.swap(scene.srcs); }
        if (devw) DestroyWindow(devw);
        for (auto& c : old) c->stop();
        editing = false; sel = -1;
        cap.start();
    }
    sceneSave();
    if (set_.fit) fitWindow();
    InvalidateRect(wnd, nullptr, FALSE);
}
// the mouse on the canvas: window dots to canvas dots
static bool toCanvas(float wx, float wy, double& cx, double& cy) {
    if (!viewPlain || viewPic.right <= viewPic.left) return false;
    cx = viewSrc.left + (wx - viewPic.left) / (viewPic.right - viewPic.left) * (viewSrc.right - viewSrc.left);
    cy = viewSrc.top + (wy - viewPic.top) / (viewPic.bottom - viewPic.top) * (viewSrc.bottom - viewSrc.top);
    return true;
}
static int layerAt(double cx, double cy) {      // the frontmost picture there (in the lock)
    for (int i = (int)scene.layers.size() - 1; i >= 0; i--) {
        const Layer& y = scene.layers[(size_t)i];
        if (cx >= y.x * scene.cw && cx < (y.x + y.w) * scene.cw && cy >= y.y * scene.ch && cy < (y.y + y.h) * scene.ch) return i;
    }
    return -1;
}
static struct { int mode = 0; double mx = 0, my = 0; Layer start; } drag;   // mode 0 none, 1 move, 2-5 a corner
static bool editDown(float wx, float wy) {      // -> it was for the layout
    double cx, cy;
    if (!toCanvas(wx, wy, cx, cy)) return false;
    std::lock_guard<std::mutex> l(scene.m);
    const double tol = 9.0 * (viewSrc.right - viewSrc.left) / (viewPic.right - viewPic.left) * dpi() / 96;
    if (sel >= 0 && sel < (int)scene.layers.size()) {   // a corner of the chosen one
        const Layer& y = scene.layers[(size_t)sel];
        for (int k = 0; k < 4; k++) {
            const double px = (k & 1 ? y.x + y.w : y.x) * scene.cw, py = (k & 2 ? y.y + y.h : y.y) * scene.ch;
            if (std::fabs(cx - px) <= tol && std::fabs(cy - py) <= tol) { drag.mode = 2 + k; drag.mx = cx; drag.my = cy; drag.start = y; return true; }
        }
    }
    sel = layerAt(cx, cy);
    if (sel >= 0) { drag.mode = 1; drag.mx = cx; drag.my = cy; drag.start = scene.layers[(size_t)sel]; }
    return true;
}
static double snapTo(double v, const std::vector<double>& to, double tol) { double best = v, d = tol; for (double t : to) if (std::fabs(t - v) < d) { d = std::fabs(t - v); best = t; } return best; }
static void editMove(float wx, float wy, bool free, bool nosnap) {
    double cx, cy;
    if (!drag.mode || !toCanvas(wx, wy, cx, cy)) return;
    std::lock_guard<std::mutex> l(scene.m);
    if (sel < 0 || sel >= (int)scene.layers.size()) return;
    Layer& y = scene.layers[(size_t)sel];
    const double W = scene.cw, H = scene.ch, tol = nosnap ? 0 : 8.0 * (viewSrc.right - viewSrc.left) / (viewPic.right - viewPic.left) * dpi() / 96;
    std::vector<double> xs = { 0, W / 2, W }, ys = { 0, H / 2, H };   // the canvas's edges and middle, and the other pictures' edges
    for (int i = 0; i < (int)scene.layers.size(); i++) if (i != sel) { auto& o = scene.layers[(size_t)i]; xs.push_back(o.x * W); xs.push_back((o.x + o.w) * W); ys.push_back(o.y * H); ys.push_back((o.y + o.h) * H); }
    const Layer& s0 = drag.start;
    if (drag.mode == 1) {
        double x0 = s0.x * W + (cx - drag.mx), y0 = s0.y * H + (cy - drag.my);
        const double w = s0.w * W, h = s0.h * H;
        const double sx = snapTo(x0, xs, tol), sx2 = snapTo(x0 + w, xs, tol), sy = snapTo(y0, ys, tol), sy2 = snapTo(y0 + h, ys, tol);
        if (sx != x0) x0 = sx; else if (sx2 != x0 + w) x0 = sx2 - w; else if (snapTo(x0 + w / 2, xs, tol) != x0 + w / 2) x0 = snapTo(x0 + w / 2, xs, tol) - w / 2;
        if (sy != y0) y0 = sy; else if (sy2 != y0 + h) y0 = sy2 - h; else if (snapTo(y0 + h / 2, ys, tol) != y0 + h / 2) y0 = snapTo(y0 + h / 2, ys, tol) - h / 2;
        y.x = x0 / W; y.y = y0 / H;
    } else {
        const int k = drag.mode - 2;            // the corner moved; the one across stays
        const double fx = (k & 1 ? s0.x : s0.x + s0.w) * W, fy = (k & 2 ? s0.y : s0.y + s0.h) * H;
        double px = snapTo(cx, xs, tol), py = snapTo(cy, ys, tol);
        double w = std::max(16.0, std::fabs(px - fx)), h = std::max(16.0, std::fabs(py - fy));
        if (!free) { const double a = s0.w * W / (s0.h * H); if (w / h > a) h = w / a; else w = h * a; }   // (its shape kept)
        y.w = w / W; y.h = h / H;
        y.x = (k & 1 ? fx : fx - w) / W; y.y = (k & 2 ? fy : fy - h) / H;
    }
}
static HMENU barMenu;
static void toggleFull() {
    const LONG s = GetWindowLongW(wnd, GWL_STYLE);
    if (!full) {
        MONITORINFO mi = { sizeof mi, {}, {}, 0 };
        GetWindowPlacement(wnd, &placed);
        GetMonitorInfoW(MonitorFromWindow(wnd, MONITOR_DEFAULTTONEAREST), &mi);
        full = true;
        SetMenu(wnd, nullptr);
        SetWindowLongW(wnd, GWL_STYLE, s & ~WS_OVERLAPPEDWINDOW);
        SetWindowPos(wnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED);
        SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED);
        say(L"Esc: back to the window.   Right click: the menu.");
    } else {
        full = false;
        SetWindowLongW(wnd, GWL_STYLE, s | WS_OVERLAPPEDWINDOW);
        SetMenu(wnd, barMenu);
        SetWindowPlacement(wnd, &placed);
        SetWindowPos(wnd, set_.top ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED);
        SetThreadExecutionState(ES_CONTINUOUS);
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
    }
}
static std::wstring stamp(const wchar_t* ext) {
    CreateDirectoryW(shots.c_str(), nullptr);
    SYSTEMTIME t;
    GetLocalTime(&t);
    return fmt(L"hdmi_%04d%02d%02d_%02d%02d%02d_%03d.%ls", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, ext);
}
static FrameP shown() { return frozen && still ? still : current(); }
static void screenshot() {
    const FrameP f = shown();
    const std::wstring n = stamp(L"png");
    say(f && savePng(shots + L"\\" + n, *f) ? L"Saved " + n : L"Could not save the screenshot");
}
static void screenshotView() {                  // the picture as shown: its shape, crop, turn and colours
    const FrameP f = shown();
    if (!f) return;
    const D2D1_RECT_F s = sourceRect(f->w, f->h);
    const double a = set_.shape == SH_STRETCH ? (s.right - s.left) / (s.bottom - s.top) : shownShape(*f);
    int H = (int)std::lround(s.bottom - s.top), W = (int)std::lround(H * a);
    if (W < s.right - s.left) { W = (int)std::lround(s.right - s.left); H = (int)std::lround(W / a); }
    if (set_.rot & 1) std::swap(W, H);
    const int z = set_.zoom;
    set_.zoom = Z_FIT;
    Frame o;
    const bool ok = viewFrame(o, W, H, false);
    set_.zoom = z;
    const std::wstring n = stamp(L"png");
    say(ok && savePng(shots + L"\\" + n, o) ? fmt(L"Saved %ls (%d x %d, as shown)", n.c_str(), W, H) : L"Could not save the picture");
}
static void copyPicture() {
    const FrameP f = shown();
    if (!f) return;
    const size_t n = sizeof(BITMAPINFOHEADER) + f->px.size() * 4;
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, n);
    if (!g) return;
    auto* b = (BITMAPINFOHEADER*)GlobalLock(g);
    *b = {};
    b->biSize = sizeof *b; b->biWidth = (LONG)f->w; b->biHeight = (LONG)f->h; b->biPlanes = 1; b->biBitCount = 32;
    uint32_t* d = (uint32_t*)(b + 1);
    for (UINT32 y = 0; y < f->h; y++) memcpy(d + (size_t)(f->h - 1 - y) * f->w, &f->px[(size_t)y * f->w], (size_t)f->w * 4);
    GlobalUnlock(g);
    bool ok = false;
    if (OpenClipboard(wnd)) { EmptyClipboard(); ok = SetClipboardData(CF_DIB, g) != nullptr; CloseClipboard(); }
    if (!ok) GlobalFree(g);
    say(ok ? L"Copied" : L"Could not copy");
}
static void record(bool sizeChanged) {
    if (rec.on) {
        const double s = rec.stop();
        if (s < 0) { say(L"Nothing was recorded: no picture came (a video paused?)", 4000); return; }
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        const double mb = GetFileAttributesExW(rec.path.c_str(), GetFileExInfoStandard, &fa) ? ((double)fa.nFileSizeHigh * 4294967296.0 + fa.nFileSizeLow) / 1e6 : 0;
        say(fmt(L"%lsRecorded %.1f s, %.1f MB (%.1f Mbit/s): %ls", sizeChanged ? L"The input changed. " : L"", s, mb, s > 0 ? mb * 8 / s : 0.0, rec.path.substr(rec.path.find_last_of(L'\\') + 1).c_str()), 6000);
        return;
    }
    if (sizeChanged) return;
    const FrameP f = current();
    if (!f) { say(L"Nothing to record"); return; }
    double fps;
    { std::lock_guard<std::mutex> l(cap.m); fps = cap.mode.fps; }
    if (playing) { std::lock_guard<std::mutex> l(play.m); fps = play.fps; }
    else if (scene.on) { std::lock_guard<std::mutex> l(scene.m); fps = scene.fps; }
    const bool withSound = playing ? play.sound.load() : scene.on ? mixer.any() : snd.running.load();
    const std::wstring n = stamp(L"mp4");
    EncOpt e;
    e.codec = set_.vcodec; e.rc = set_.vrc; e.mbit = set_.vmbit; e.quality = set_.vqual; e.speed = set_.vspeed; e.key = set_.vkey;
    e.bf = set_.vbf; e.prof = set_.vprof; e.hw = set_.vhw; e.scale = set_.vscale; e.audio = set_.vaudio;
    std::wstring why;
    HRESULT hr = rec.start(shots + L"\\" + n, *f, fps, wholeShape(f->w, f->h), withSound, e);
    if (FAILED(hr) && e.codec == 1) { e.codec = 0; why = L"No HEVC encoder: H.264. "; hr = rec.start(shots + L"\\" + n, *f, fps, wholeShape(f->w, f->h), withSound, e); }
    if (FAILED(hr) && e.hw) { e.hw = 0; why += L"The graphics card's encoder refused: software. "; hr = rec.start(shots + L"\\" + n, *f, fps, wholeShape(f->w, f->h), withSound, e); }
    recAt = nowS();
    say(SUCCEEDED(hr) ? why + L"Recording, " + rec.info + (playing && play.paused ? L". Paused: it records when the video plays." : L". R stops it.") : fmt(L"Could not start recording (%08lX)", (unsigned long)hr), SUCCEEDED(hr) ? 6000 : 4000);
}

static void gifKey() {                          // G: start, stop and write (30 s at the most)
    if (clip.busy) return;
    if (!clip.on && clip.shots.empty()) { clip.start(true, 30); say(L"GIF recording. G stops it (30 seconds at the most)."); return; }
    clip.busy = true;
    double end = 0;
    auto v = std::make_shared<std::vector<Clip::Shot>>(clip.take(end));
    const std::wstring n = stamp(L"gif"), path = shots + L"\\" + n;
    say(fmt(L"Writing the GIF, %d pictures...", (int)v->size()), 60000);
    std::thread([v, end, n, path] {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool ok = Clip::saveGif(path, *v, end);
        CoUninitialize();
        clip.busy = false;
        if (HWND w = cap.wnd) { auto* s = new std::wstring(ok ? L"Saved " + n : L"Could not write the GIF"); if (!PostMessageW(w, WM_APP, 5, (LPARAM)s)) delete s; }
    }).detach();
}
static const wchar_t* const SHAPE_NAME[SHAPES] = { L"By itself, from the input", L"As sent (square dots)", L"4:3", L"16:9", L"16:10", L"5:4", L"21:9", L"Stretched to the window" };
static const wchar_t* const ZOOM_NAME[ZOOMS] = { L"Fit the window", L"Whole steps (1x, 2x, 3x...)", L"Fill the window (edges cut off)", L"Actual size" };
static const struct { const wchar_t* name; int id; } DO[] = {
    { L"shot", ID_SHOT }, { L"shot-as-shown", ID_SHOTV }, { L"copy", ID_COPY }, { L"record", ID_REC }, { L"video", ID_VIDEO }, { L"gif", ID_GIF }, { L"freeze", ID_FREEZE }, { L"device", ID_DEVSET }, { L"scene", ID_SCENE }, { L"edit", ID_EDIT },
    { L"layout-pip", ID_LAYOUT }, { L"layout-side", ID_LAYOUT + 1 }, { L"layout-column", ID_LAYOUT + 2 }, { L"layout-grid", ID_LAYOUT + 3 }, { L"play", ID_PLAY }, { L"pause", ID_PAUSE }, { L"stop-playing", ID_STOPPLAY }, { L"next-frame", ID_NEXTF }, { L"prev-frame", ID_PREVF }, { L"crop", ID_CROP }, { L"smooth", ID_SMOOTH },
    { L"levels", ID_LEVELS }, { L"adjust", ID_ADJ }, { L"top", ID_TOP }, { L"bar", ID_BAR }, { L"buttons", ID_CTL }, { L"full", ID_FULL }, { L"fit", ID_SIZE }, { L"rotate", ID_ROT }, { L"fliph", ID_FLIPH },
    { L"flipv", ID_FLIPV }, { L"mute", ID_MUTE }, { L"louder", ID_LOUDER }, { L"quieter", ID_QUIETER }, { L"follow", ID_FOLLOW }, { L"help", ID_HELP }, { L"reset", ID_NEUTRAL },
    { L"auto", ID_SHAPE + SH_AUTO }, { L"sent", ID_SHAPE + SH_SENT }, { L"4:3", ID_SHAPE + SH_43 }, { L"16:9", ID_SHAPE + SH_169 }, { L"16:10", ID_SHAPE + SH_1610 },
    { L"5:4", ID_SHAPE + SH_54 }, { L"21:9", ID_SHAPE + SH_219 }, { L"stretch", ID_SHAPE + SH_STRETCH }, { L"zoom-fit", ID_ZOOM + Z_FIT }, { L"zoom-whole", ID_ZOOM + Z_WHOLE },
    { L"zoom-fill", ID_ZOOM + Z_FILL }, { L"zoom-1", ID_ZOOM + Z_ONE }, { L"exit", ID_EXIT } };

static HMENU pops[7];
static void fillMenu(HMENU m) {                 // as it opens: its entries as things are now
    while (GetMenuItemCount(m) > 0) DeleteMenu(m, 0, MF_BYPOSITION);
    auto item = [m](int id, const std::wstring& s, bool on = false, bool grey = false) { AppendMenuW(m, MF_STRING | (on ? MF_CHECKED : 0) | (grey ? MF_GRAYED : 0), (UINT_PTR)id, s.c_str()); };
    auto line = [m] { AppendMenuW(m, MF_SEPARATOR, 0, nullptr); };
    if (m == pops[0]) {
        item(ID_SHOT, L"Save a screenshot\tS"); item(ID_SHOTV, L"Save it as shown (shape, crop, colours)\tShift+S"); item(ID_COPY, L"Copy the picture\tCtrl+C"); line();
        item(ID_REC, rec.on ? L"Stop recording\tR" : L"Record a video (MP4)\tR"); item(ID_VIDEO, L"Video settings (H.264, HEVC)...\tShift+R"); item(ID_GIF, clip.on ? L"Stop and save the GIF\tG" : L"Record a GIF (30 s at the most)\tG"); item(ID_FREEZE, L"Freeze\tSpace", frozen, playing); line();
        if (playing) { item(ID_PAUSE, play.paused ? L"Play\tSpace" : L"Pause\tSpace"); item(ID_NEXTF, L"Next frame\t."); item(ID_PREVF, L"Frame before\t,"); item(ID_STOPPLAY, L"Stop playing: the live picture\tEsc"); }
        item(ID_PLAY, L"Play a video...\tP"); line();
        item(ID_FOLDER, L"Open the pictures and videos folder"); line(); item(ID_EXIT, L"Exit");
    } else if (m == pops[1]) {
        for (int i = 0; i < SHAPES; i++) {
            static const wchar_t* const k[SHAPES] = { L"\t1", L"\t4", L"\t2", L"\t3", L"", L"", L"", L"\t5" };
            item(ID_SHAPE + i, std::wstring(SHAPE_NAME[i]) + k[i], set_.shape == i);
        }
        line();
        for (int i = 0; i < ZOOMS; i++) item(ID_ZOOM + i, std::wstring(ZOOM_NAME[i]) + (i ? L"" : L"\tZ for the next"), set_.zoom == i, set_.shape == SH_STRETCH);
        line();
        item(ID_CROP, L"Crop the black borders\tB", set_.crop); item(ID_ROT, L"Turn a quarter\tO", set_.rot); item(ID_FLIPH, L"Flip left to right\tH", set_.fliph); item(ID_FLIPV, L"Flip top to bottom\tV", set_.flipv); line();
        item(ID_ADJ, L"Adjust colours, size and crop...\tA"); item(ID_SMOOTH, L"Smooth scaling\tM", set_.smooth); item(ID_LEVELS, L"Widen dull levels (16-235)\tL", set_.levels); item(ID_NEUTRAL, L"Everything back to normal");
    } else if (m == pops[2]) {
        item(ID_FULL, L"Full screen\tF11 or double click", full); item(ID_SIZE, L"Fit to the picture now\tW", false, full); item(ID_FIT, L"Always fit to the picture's shape", set_.fit); line();
        item(ID_TOP, L"Always on top\tT", set_.top); item(ID_BAR, L"Status line\tI", set_.bar); item(ID_CTL, L"Buttons (record, play...)\tK", set_.ctl);
    } else if (m == pops[3]) {
        item(ID_MUTE, L"Sound\tN", !set_.mute); item(ID_LOUDER, L"Louder\t+"); item(ID_QUIETER, L"Quieter\t-"); line();
        item(0, fmt(L"Volume %d%%", set_.volume), false, true); item(0, snd.running ? L"The device's sound is playing" : L"No sound from this device", false, true);
    } else if (m == pops[4]) {
        std::lock_guard<std::mutex> l(cap.m);
        const std::wstring in = inputText(cap.input);
        item(0, in.empty() ? L"The device does not say what comes in" : L"Coming in: " + in, false, true);
        item(ID_FOLLOW, L"Capture size follows the input\tF", cap.follow); item(ID_DEVSET, L"Device settings: picture, flips, camera...\tD"); line();
        item(ID_AUTO, L"The HDMI capture device (found by itself)", cap.wantLink.empty());
        for (size_t i = 0; i < cap.devices.size() && i < 50; i++) item(ID_DEV + (int)i, cap.devices[i].name, cap.devices[i].link == cap.openLink && !cap.wantLink.empty());
        line();
        UINT32 h = 0;
        for (size_t i = 0; i < cap.modes.size() && i < 400; i++) {   // the fast ones (and the one in use): the rest are in --list
            auto& x = cap.modes[i];
            const bool now = x.index == cap.mode.index;
            if (!now && (x.fps < 24 || x.sub == MFVideoFormat_NV12)) continue;
            AppendMenuW(m, MF_STRING | (now ? MF_CHECKED : 0) | (h && x.h != h && GetMenuItemCount(m) > 30 ? MF_MENUBARBREAK : 0), (UINT_PTR)(ID_MODE + (int)i), fmt(L"%u x %u, %.4g a second (%ls)", x.w, x.h, x.fps, subName(x.sub).c_str()).c_str());
            h = x.h;
        }
    } else if (m == pops[5]) { item(ID_HELP, L"Keys\tF1", helpOn); item(ID_ABOUT, L"About"); }
    else if (m == pops[6]) {
        item(ID_SCENE, L"Scene: several devices on one canvas\tQ", scene.on); item(ID_EDIT, L"Edit the layout\tE", editing, !scene.on); line();
        auto sub_ = [m](const wchar_t* name, HMENU s, bool grey = false) { AppendMenuW(m, MF_POPUP | (grey ? MF_GRAYED : 0), (UINT_PTR)s, name); };
        HMENU a = CreatePopupMenu();
        { std::lock_guard<std::mutex> l(cap.m); }
        auto devs = listDevices();
        for (size_t i = 0; i < devs.size() && i < 50; i++) {
            bool in = false;
            { std::lock_guard<std::mutex> l(scene.m); for (auto& y : scene.layers) in |= y.link == devs[i].link; }
            AppendMenuW(a, MF_STRING | (in ? MF_CHECKED | MF_GRAYED : 0), (UINT_PTR)(ID_ADDDEV + (int)i), devs[i].name.c_str());
        }
        sub_(L"Add a device", a, !scene.on);
        HMENU q = CreatePopupMenu();
        for (int i = 0; i < 4; i++) AppendMenuW(q, MF_STRING, (UINT_PTR)(ID_LAYOUT + i), (const wchar_t* const[]) { L"Picture in picture", L"Side by side", L"One big and a column", L"Grid" }[i]);
        sub_(L"Quick layouts", q, !scene.on);
        HMENU c = CreatePopupMenu();
        static const int CS[][2] = { { 1280, 720 }, { 1920, 1080 }, { 2560, 1440 }, { 3840, 2160 }, { 768, 576 } };
        for (int i = 0; i < 5; i++) AppendMenuW(c, MF_STRING | (scene.cw == CS[i][0] && scene.ch == CS[i][1] ? MF_CHECKED : 0), (UINT_PTR)(ID_CANVAS + i), fmt(L"%d x %d%ls", CS[i][0], CS[i][1], i == 4 ? L" (4:3)" : L"").c_str());
        AppendMenuW(c, MF_SEPARATOR, 0, nullptr);
        for (int i = 0; i < 4; i++) { const int r = (const int[]) { 25, 30, 50, 60 }[i]; AppendMenuW(c, MF_STRING | (scene.fps == r ? MF_CHECKED : 0), (UINT_PTR)(ID_RATE + i), fmt(L"%d a second", r).c_str()); }
        sub_(L"Canvas size and rate (the recording's)", c);
        HMENU g = CreatePopupMenu();
        static const uint32_t BG[] = { 0x000000, 0x202024, 0x00B140, 0x0047BB };
        for (int i = 0; i < 4; i++) AppendMenuW(g, MF_STRING | (scene.bg == BG[i] ? MF_CHECKED : 0), (UINT_PTR)(ID_BG + i), (const wchar_t* const[]) { L"Black", L"Dark grey", L"Green (to key out)", L"Blue (to key out)" }[i]);
        sub_(L"Background", g);
    }
}
static void makeMenus() {
    static const wchar_t* const n[7] = { L"File", L"Picture", L"Window", L"Sound", L"Input", L"Help", L"Scene" };
    barMenu = CreateMenu();
    for (int i = 0; i < 7; i++) { pops[i] = CreatePopupMenu(); AppendMenuW(pops[i], MF_STRING, 0, L"-"); AppendMenuW(barMenu, MF_POPUP, (UINT_PTR)pops[i], n[i]); }
}
static void layerMenu(int i, int x, int y) {
    menuLayer = i;
    Layer ly;
    { std::lock_guard<std::mutex> l(scene.m); if (i < 0 || i >= (int)scene.layers.size()) return; ly = scene.layers[(size_t)i]; }
    HMENU m = CreatePopupMenu();
    auto item = [m](int id, const std::wstring& s, bool on = false) { AppendMenuW(m, MF_STRING | (on ? MF_CHECKED : 0), (UINT_PTR)id, s.c_str()); };
    item(0, ly.name); EnableMenuItem(m, 0, MF_BYCOMMAND | MF_GRAYED); AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    item(ID_LDEV, L"Device settings: picture size, flips, camera...");
    item(ID_LFRONT, L"Bring to the front"); item(ID_LBACK, L"Send to the back"); item(ID_LFIT, L"Its own shape"); item(ID_LFILL, L"Fill the canvas");
    item(ID_LSHARP, L"Sharp dots when enlarged (for the CPC)", ly.sharp != 0); item(ID_LSTRETCH, L"Stretched to its box (else its own shape)", ly.stretch != 0); AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    item(ID_LMUTE, L"Its sound in the mix", !ly.mute); item(ID_LVOLUP, fmt(L"Louder (now %d%%)", ly.vol)); item(ID_LVOLDN, L"Quieter"); AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    item(ID_LREMOVE, L"Take it out of the scene");
    SetCursor(LoadCursorW(nullptr, IDC_ARROW));
    TrackPopupMenu(m, TPM_RIGHTBUTTON, x, y, 0, wnd, nullptr);
    DestroyMenu(m);
}
static void popAt(int kind) {                   // a button's menu: devices to add, or layouts and canvas
    HMENU src = GetSubMenu(barMenu, 6);
    fillMenu(src);
    HMENU m = GetSubMenu(src, kind == 0 ? 3 : 4);
    if (!m) return;
    POINT p; GetCursorPos(&p);
    if (kind == 1) {                            // (layouts, then the canvas's own submenu as part of it)
        HMENU all = CreatePopupMenu();
        AppendMenuW(all, MF_POPUP, (UINT_PTR)m, L"Quick layouts"); AppendMenuW(all, MF_POPUP, (UINT_PTR)GetSubMenu(src, 5), L"Canvas size and rate"); AppendMenuW(all, MF_POPUP, (UINT_PTR)GetSubMenu(src, 6), L"Background");
        TrackPopupMenu(all, TPM_RIGHTBUTTON, p.x, p.y, 0, wnd, nullptr);
        for (int i = 0; i < 3; i++) RemoveMenu(all, 0, MF_BYPOSITION);
        DestroyMenu(all);
    } else TrackPopupMenu(m, TPM_RIGHTBUTTON, p.x, p.y, 0, wnd, nullptr);
}
static void contextMenu(int x, int y) {
    HMENU m = CreatePopupMenu();
    static const wchar_t* const n[7] = { L"File", L"Picture", L"Window", L"Sound", L"Input", L"Help", L"Scene" };
    for (int i = 0; i < 7; i++) AppendMenuW(m, MF_POPUP, (UINT_PTR)pops[i], n[i]);
    SetCursor(LoadCursorW(nullptr, IDC_ARROW));
    TrackPopupMenu(m, TPM_RIGHTBUTTON, x, y, 0, wnd, nullptr);
    for (int i = 0; i < 7; i++) RemoveMenu(m, 0, MF_BYPOSITION);   // (the menu bar's own)
    DestroyMenu(m);
    mouseAt = GetTickCount64();
}

// the Adjust window: sliders
static const struct { const wchar_t* name; int lo, hi, def; int Settings::* v; double div; } SL[] = {
    { L"Brightness", -100, 100, 0, &Settings::bright, 1 }, { L"Contrast", 0, 200, 100, &Settings::contrast, 1 },
    { L"Colour", 0, 200, 100, &Settings::colour, 1 }, { L"Gamma", 40, 250, 100, &Settings::gamma, 1 },
    { L"Width", 50, 150, 100, &Settings::wide, 1 }, { L"Height", 50, 150, 100, &Settings::tall, 1 },
    { L"Crop left", 0, 400, 0, &Settings::cl, 10 }, { L"Crop right", 0, 400, 0, &Settings::cr, 10 },
    { L"Crop top", 0, 400, 0, &Settings::ct, 10 }, { L"Crop bottom", 0, 400, 0, &Settings::cb, 10 } };
#define SLIDERS 10
static HWND slT[SLIDERS], slL[SLIDERS];
static void showSliders(int only = -1) {
    for (int i = 0; i < SLIDERS; i++) {
        if (only >= 0 && i != only) continue;
        if (only < 0) SendMessageW(slT[i], TBM_SETPOS, TRUE, set_.*SL[i].v - SL[i].lo);
        SetWindowTextW(slL[i], fmt(L"%ls: %.4g%%", SL[i].name, (set_.*SL[i].v) / SL[i].div).c_str());
    }
}
static void resetAll() {
    for (auto& s : SL) set_.*s.v = s.def;
    set_.levels = set_.crop = set_.rot = set_.fliph = set_.flipv = 0; set_.shape = SH_AUTO; set_.zoom = Z_FIT;
    if (adj) showSliders();
}
static LRESULT CALLBACK adjProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (LRESULT r; themed(h, m, w, l, r)) return r;
    switch (m) {
    case WM_HSCROLL:
        for (int i = 0; i < SLIDERS; i++) if ((HWND)l == slT[i]) { set_.*SL[i].v = SL[i].lo + (int)SendMessageW(slT[i], TBM_GETPOS, 0, 0); showSliders(i); }
        InvalidateRect(wnd, nullptr, FALSE);
        return 0;
    case WM_COMMAND:
        if (LOWORD(w) == ID_RESET) { for (auto& s : SL) set_.*s.v = s.def; showSliders(); InvalidateRect(wnd, nullptr, FALSE); }
        if (LOWORD(w) == IDCANCEL) DestroyWindow(h);
        return 0;
    case WM_CLOSE: DestroyWindow(h); return 0;
    case WM_DESTROY: adj = nullptr; save(); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
static void openAdjust() {
    if (adj) { SetForegroundWindow(adj); return; }
    const int d = dpi();
    auto z = [d](int v) { return MulDiv(v, d, 96); };
    const int rows = SLIDERS / 2, rh = 48;
    RECT r = { 0, 0, z(560), z(rows * rh + 56) };
    AdjustWindowRectExForDpi(&r, WS_POPUPWINDOW | WS_CAPTION, FALSE, WS_EX_TOOLWINDOW, (UINT)d);
    RECT p;
    GetWindowRect(wnd, &p);
    HINSTANCE hi = GetModuleHandleW(nullptr);
    adj = CreateWindowExW(WS_EX_TOOLWINDOW, L"hdmiviewAdjust", L"Adjust the picture", WS_POPUPWINDOW | WS_CAPTION | WS_VISIBLE, p.left + z(40), p.top + z(80),
                          r.right - r.left, r.bottom - r.top, wnd, nullptr, hi, nullptr);
    static HFONT f;
    NONCLIENTMETRICSW nc{};
    nc.cbSize = sizeof nc;
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof nc, &nc, 0, (UINT)d);
    if (f) DeleteObject(f);
    f = CreateFontIndirectW(&nc.lfMessageFont);
    for (int k = 0; k < SLIDERS; k++) {         // colours and shape on the left, the crop on the right
        const int i = k, col = k < rows ? 0 : 1, x = col * 276, y = 10 + (k % rows) * rh;
        slL[i] = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE, z(14 + x), z(y), z(250), z(18), adj, nullptr, hi, nullptr);
        slT[i] = CreateWindowExW(0, TRACKBAR_CLASSW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | TBS_NOTICKS, z(6 + x), z(y + 18), z(268), z(26), adj, nullptr, hi, nullptr);
        SendMessageW(slL[i], WM_SETFONT, (WPARAM)f, 0);
        SendMessageW(slT[i], TBM_SETRANGEMIN, FALSE, 0); SendMessageW(slT[i], TBM_SETRANGEMAX, FALSE, SL[i].hi - SL[i].lo);   // (from 0: a negative end is not taken)
        SendMessageW(slT[i], TBM_SETPAGESIZE, 0, 5);
    }
    HWND b = CreateWindowExW(0, L"BUTTON", L"Reset", WS_CHILD | WS_VISIBLE | WS_TABSTOP, z(14), z(rows * rh + 16), z(90), z(28), adj, (HMENU)(UINT_PTR)ID_RESET, hi, nullptr);
    SendMessageW(b, WM_SETFONT, (WPARAM)f, 0);
    themeWindow(adj);
    showSliders();
}
// the Video settings window: lists and sliders, saved in hdmiview.ini, used from the next recording
static HWND vid;
static const struct { const wchar_t* name; int Settings::* v; int lo, hi; const wchar_t* items; } VROW[] = {
    { L"Codec", &Settings::vcodec, 0, 1, L"H.264 (plays everywhere)|HEVC / H.265 (smaller files)" },
    { L"Rate control", &Settings::vrc, 0, 3, L"Automatic, from the picture size|Constant bitrate|Variable bitrate|Constant quality" },
    { L"Bitrate", &Settings::vmbit, 1, 100, nullptr }, { L"Quality", &Settings::vqual, 1, 100, nullptr },
    { L"Speed or quality", &Settings::vspeed, 0, 100, nullptr }, { L"Keyframe", &Settings::vkey, 0, 10, nullptr },
    { L"Profile (H.264)", &Settings::vprof, 0, 2, L"Baseline|Main|High" },
    { L"B-frames", &Settings::vbf, -1, 3, L"The encoder's choice|None|1|2|3" },
    { L"Encoder", &Settings::vhw, 0, 1, L"Software (H.264 only)|The graphics card's, if there is one" },
    { L"Enlarge", &Settings::vscale, 1, 4, L"1x|2x, sharp (each dot 2 x 2)|3x, sharp|4x, sharp" },
    { L"Sound (AAC)", &Settings::vaudio, 0, 3, L"96 kbit/s|128 kbit/s|160 kbit/s|192 kbit/s" } };
#define VROWS 11
static HWND vC[VROWS], vL[VROWS], vNote;
static std::wstring vText(int i) {
    const int v = set_.*VROW[i].v;
    switch (i) {
    case 2: return fmt(L"Bitrate: %d Mbit/s, about %d MB a minute", v, (int)std::lround(v * 7.5));
    case 3: return fmt(L"Quality: %d (100 best, the biggest files)", v);
    case 4: return fmt(L"Speed or quality: %d (0 fastest, 100 best)", v);
    case 5: return v ? fmt(L"A keyframe every %d s (to jump around in the video)", v) : std::wstring(L"Keyframes: the encoder's choice");
    }
    return VROW[i].name;
}
static void showVideo() {
    for (int i = 0; i < VROWS; i++) {
        const int v = set_.*VROW[i].v - VROW[i].lo;
        if (VROW[i].items) SendMessageW(vC[i], CB_SETCURSEL, (WPARAM)v, 0); else SendMessageW(vC[i], TBM_SETPOS, TRUE, v);
        SetWindowTextW(vL[i], vText(i).c_str());
    }
    const bool rate = set_.vrc == 1 || set_.vrc == 2;
    for (int i : { 2 }) { EnableWindow(vC[i], rate); greyLabel(vL[i], rate); }
    for (int i : { 3 }) { EnableWindow(vC[i], set_.vrc == 3); greyLabel(vL[i], set_.vrc == 3); }
    EnableWindow(vC[6], set_.vcodec == 0); greyLabel(vL[6], set_.vcodec == 0);
    EnableWindow(vC[8], set_.vcodec == 0); greyLabel(vL[8], set_.vcodec == 0);
    SetWindowTextW(vNote, rec.on ? L"Recording now: the changes count from the next recording." :
        set_.vcodec ? L"HEVC: about a third smaller than H.264 for the same picture. Windows' own player needs Microsoft's HEVC Video Extensions; VLC plays it as it is. No HEVC encoder: H.264."
                    : L"Settings an encoder cannot take, it leaves as its own: R says which encoder, and what it did not take.");
}
static LRESULT CALLBACK vidProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (LRESULT r; themed(h, m, w, l, r)) return r;
    switch (m) {
    case WM_HSCROLL:
        for (int i = 0; i < VROWS; i++) if (!VROW[i].items && (HWND)l == vC[i]) { set_.*VROW[i].v = VROW[i].lo + (int)SendMessageW(vC[i], TBM_GETPOS, 0, 0); SetWindowTextW(vL[i], vText(i).c_str()); }
        return 0;
    case WM_COMMAND:
        if (HIWORD(w) == CBN_SELCHANGE) for (int i = 0; i < VROWS; i++) if ((HWND)l == vC[i]) { set_.*VROW[i].v = VROW[i].lo + (int)SendMessageW(vC[i], CB_GETCURSEL, 0, 0); showVideo(); save(); }
        if (LOWORD(w) == ID_VDEF) { const Settings d; for (auto& r : VROW) set_.*r.v = d.*r.v; showVideo(); save(); }
        if (LOWORD(w) == IDCANCEL || LOWORD(w) == IDOK) DestroyWindow(h);
        return 0;
    case WM_CLOSE: DestroyWindow(h); return 0;
    case WM_DESTROY: vid = nullptr; save(); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
static void openVideo() {
    if (vid) { showVideo(); SetForegroundWindow(vid); return; }
    const int d = dpi();
    auto z = [d](int v) { return MulDiv(v, d, 96); };
    int y = 10;
    for (auto& r : VROW) y += r.items ? 34 : 50;
    RECT r = { 0, 0, z(480), z(y + 100) };
    AdjustWindowRectExForDpi(&r, WS_POPUPWINDOW | WS_CAPTION, FALSE, WS_EX_TOOLWINDOW, (UINT)d);
    RECT p;
    GetWindowRect(wnd, &p);
    HINSTANCE hi = GetModuleHandleW(nullptr);
    vid = CreateWindowExW(WS_EX_TOOLWINDOW, L"hdmiviewVideo", L"Video settings", WS_POPUPWINDOW | WS_CAPTION | WS_VISIBLE, p.left + z(60), p.top + z(60),
                          r.right - r.left, r.bottom - r.top, wnd, nullptr, hi, nullptr);
    static HFONT f;
    NONCLIENTMETRICSW nc{};
    nc.cbSize = sizeof nc;
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof nc, &nc, 0, (UINT)d);
    if (f) DeleteObject(f);
    f = CreateFontIndirectW(&nc.lfMessageFont);
    y = 10;
    for (int i = 0; i < VROWS; i++) {
        if (VROW[i].items) {                    // a list: its name on the left
            vL[i] = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE, z(14), z(y + 4), z(130), z(20), vid, nullptr, hi, nullptr);
            vC[i] = CreateWindowExW(0, WC_COMBOBOXW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, z(150), z(y), z(314), z(200), vid, nullptr, hi, nullptr);
            std::wstring s = VROW[i].items;
            for (size_t a = 0; a <= s.size();) { size_t b = s.find(L'|', a); if (b == std::wstring::npos) b = s.size(); SendMessageW(vC[i], CB_ADDSTRING, 0, (LPARAM)s.substr(a, b - a).c_str()); a = b + 1; }
            y += 34;
        } else {                                // a slider: what it is set to above it
            vL[i] = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE, z(14), z(y), z(450), z(18), vid, nullptr, hi, nullptr);
            vC[i] = CreateWindowExW(0, TRACKBAR_CLASSW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | TBS_NOTICKS, z(6), z(y + 18), z(466), z(26), vid, nullptr, hi, nullptr);
            SendMessageW(vC[i], TBM_SETRANGEMIN, FALSE, 0); SendMessageW(vC[i], TBM_SETRANGEMAX, FALSE, VROW[i].hi - VROW[i].lo);
            SendMessageW(vC[i], TBM_SETPAGESIZE, 0, i == 5 ? 1 : 5);
            y += 50;
        }
        SendMessageW(vL[i], WM_SETFONT, (WPARAM)f, 0); SendMessageW(vC[i], WM_SETFONT, (WPARAM)f, 0);
    }
    vNote = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE, z(14), z(y + 4), z(452), z(50), vid, nullptr, hi, nullptr);
    SendMessageW(vNote, WM_SETFONT, (WPARAM)f, 0);
    HWND b = CreateWindowExW(0, L"BUTTON", L"Defaults", WS_CHILD | WS_VISIBLE | WS_TABSTOP, z(14), z(y + 60), z(90), z(28), vid, (HMENU)(UINT_PTR)ID_VDEF, hi, nullptr);
    SendMessageW(b, WM_SETFONT, (WPARAM)f, 0);
    b = CreateWindowExW(0, L"BUTTON", L"Close", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, z(374), z(y + 60), z(90), z(28), vid, (HMENU)(UINT_PTR)IDOK, hi, nullptr);
    SendMessageW(b, WM_SETFONT, (WPARAM)f, 0);
    themeWindow(vid);
    showVideo();
}
// the Device settings window: one device's picture size, flips and turn, and its camera's own controls
static int devGen = -1;
static std::vector<Ctl> devCtls;                // what the window shows
static std::vector<Mode> devModes;
static HWND devMode, devFH, devFV, devRot, devSl[32], devLb[32], devAu[32];
static HFONT devFont;
enum { DV_MODE = 5200, DV_FH, DV_FV, DV_ROT, DV_DEF, DV_SL = 5300, DV_AU = 5400 };
static std::wstring ctlText(const Ctl& c) {
    std::wstring v = fmt(L"%ld", c.val);
    if (!c.kind && c.prop == 10) v = c.val == 1 ? L"50" : c.val == 2 ? L"60" : L"off";
    return c.name + L": " + v + (c.flags & 1 ? L" (auto)" : L"");
}
static void buildDevice();
static LRESULT CALLBACK devProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (LRESULT r; themed(h, m, w, l, r)) return r;
    switch (m) {
    case WM_TIMER: if (devFor && devFor->gen != devGen) buildDevice(); return 0;   // (the device opened again: its controls may differ)
    case WM_HSCROLL:
        for (size_t i = 0; i < devCtls.size() && i < 32; i++) if ((HWND)l == devSl[i]) {
            Ctl& c = devCtls[i];
            const long st = std::max(1L, c.stepv);
            c.val = c.lo + (long)SendMessageW(devSl[i], TBM_GETPOS, 0, 0) * st;
            c.flags = 2;                        // (moved by hand: manual)
            SendMessageW(devAu[i], BM_SETCHECK, BST_UNCHECKED, 0);
            SetWindowTextW(devLb[i], ctlText(c).c_str());
            if (devFor) devFor->setCtl(c);
            if (LOWORD(w) == SB_ENDSCROLL || LOWORD(w) == SB_THUMBPOSITION) if (devFor) { std::lock_guard<std::mutex> g(devFor->m); devFor->saveCfg(); }
        }
        return 0;
    case WM_COMMAND: {
        const int id = LOWORD(w);
        if (!devFor) return 0;
        Capture& c = *devFor;
        if (id == DV_MODE && HIWORD(w) == CBN_SELCHANGE) {
            const int k = (int)SendMessageW(devMode, CB_GETCURSEL, 0, 0);
            std::lock_guard<std::mutex> g(c.m);
            const bool stick = usbId(c.openLink).compare(0, 8, L"vid_534d") == 0;
            if (stick && k == 0) c.follow = true;
            else if (const int i = k - (stick ? 1 : 0); i >= 0 && i < (int)devModes.size()) { auto& x = devModes[(size_t)i]; c.wantW = x.w; c.wantH = x.h; c.wantFps = x.fps; c.wantSub = x.sub; c.follow = false; }
            c.reopen = true; c.saveCfg();
        }
        if (id == DV_FH || id == DV_FV) { (id == DV_FH ? c.fliph : c.flipv) = SendMessageW((HWND)l, BM_GETCHECK, 0, 0) == BST_CHECKED; std::lock_guard<std::mutex> g(c.m); c.saveCfg(); }
        if (id == DV_ROT && HIWORD(w) == CBN_SELCHANGE) { c.rot = (int)SendMessageW(devRot, CB_GETCURSEL, 0, 0) & 3; std::lock_guard<std::mutex> g(c.m); c.saveCfg(); }
        if (id >= DV_AU && id < DV_AU + 32 && (size_t)(id - DV_AU) < devCtls.size()) {
            Ctl& x = devCtls[(size_t)(id - DV_AU)];
            x.flags = SendMessageW((HWND)l, BM_GETCHECK, 0, 0) == BST_CHECKED ? 1 : 2;
            c.setCtl(x);
            SetWindowTextW(devLb[id - DV_AU], ctlText(x).c_str());
            EnableWindow(devSl[id - DV_AU], !(x.flags & 1));
            std::lock_guard<std::mutex> g(c.m); c.saveCfg();
        }
        if (id == DV_DEF) {                     // everything back to the device's own
            for (auto& x : devCtls) { x.val = x.def; x.flags = x.caps & 1 ? 1 : 2; c.setCtl(x); }
            c.fliph = c.flipv = c.rot = 0;
            { std::lock_guard<std::mutex> g(c.m); c.saveCfg(); }
            devGen = -1; buildDevice();
        }
        if (id == IDCANCEL || id == IDOK) DestroyWindow(h);
        return 0;
    }
    case WM_CLOSE: DestroyWindow(h); return 0;
    case WM_DESTROY: devw = nullptr; devFor = nullptr; return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
// (again) the window's insides, from what the device has now
static void buildDevice() {
    if (!devw || !devFor) return;
    Capture& c = *devFor;
    std::wstring name, link;
    bool follow;
    UINT32 cw, ch; double cf; GUID cs;
    {
        std::lock_guard<std::mutex> g(c.m);
        devGen = c.gen; devCtls = c.ctls; devModes.clear();
        for (auto& x : c.modes) {               // (NV12 only where nothing else gives that size and rate: the stick's are copies)
            bool other = false;
            for (auto& o : c.modes) other |= o.sub != MFVideoFormat_NV12 && o.w == x.w && o.h == x.h && std::fabs(o.fps - x.fps) < 0.1;
            if (x.sub != MFVideoFormat_NV12 || !other) devModes.push_back(x);
        }
        name = c.name; link = c.openLink; follow = c.follow; cw = c.mode.w; ch = c.mode.h; cf = c.mode.fps; cs = c.mode.sub;
    }
    for (HWND k = GetWindow(devw, GW_CHILD); k; k = GetWindow(devw, GW_CHILD)) DestroyWindow(k);
    const int d = dpi();
    auto z = [d](int v) { return MulDiv(v, d, 96); };
    HINSTANCE hi = GetModuleHandleW(nullptr);
    auto mk = [&](const wchar_t* cls, const wchar_t* t, DWORD st, int x, int y, int w, int h, int id) {
        HWND k = CreateWindowExW(0, cls, t, WS_CHILD | WS_VISIBLE | st, z(x), z(y), z(w), z(h), devw, (HMENU)(INT_PTR)id, hi, nullptr);
        SendMessageW(k, WM_SETFONT, (WPARAM)devFont, 0);
        return k;
    };
    const bool stick = usbId(link).compare(0, 8, L"vid_534d") == 0;
    SetWindowTextW(devw, (L"Device settings: " + (name.empty() ? std::wstring(L"not open yet") : name)).c_str());
    int y = 10;
    mk(L"STATIC", L"Picture", 0, 14, y + 4, 90, 20, 0);
    devMode = mk(WC_COMBOBOXW, L"", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, 110, y, 470, 400, DV_MODE);
    int sel = -1;
    if (stick) { SendMessageW(devMode, CB_ADDSTRING, 0, (LPARAM)L"Follow what comes in at the HDMI socket"); if (follow) sel = 0; }
    for (size_t i = 0; i < devModes.size(); i++) {
        auto& x = devModes[i];
        SendMessageW(devMode, CB_ADDSTRING, 0, (LPARAM)fmt(L"%u x %u, %.4g a second (%ls)", x.w, x.h, x.fps, subName(x.sub).c_str()).c_str());
        if (sel < 0 && !follow && x.w == cw && x.h == ch && x.sub == cs && std::fabs(x.fps - cf) < 0.1) sel = (int)i + (stick ? 1 : 0);
    }
    SendMessageW(devMode, CB_SETCURSEL, (WPARAM)sel, 0);
    y += 36;
    devFH = mk(L"BUTTON", L"Flip left to right", WS_TABSTOP | BS_AUTOCHECKBOX, 110, y, 150, 22, DV_FH);
    devFV = mk(L"BUTTON", L"Flip top to bottom", WS_TABSTOP | BS_AUTOCHECKBOX, 270, y, 150, 22, DV_FV);
    SendMessageW(devFH, BM_SETCHECK, c.fliph ? BST_CHECKED : BST_UNCHECKED, 0); SendMessageW(devFV, BM_SETCHECK, c.flipv ? BST_CHECKED : BST_UNCHECKED, 0);
    mk(L"STATIC", L"Turn", 0, 430, y + 3, 40, 20, 0);
    devRot = mk(WC_COMBOBOXW, L"", WS_TABSTOP | CBS_DROPDOWNLIST, 470, y - 2, 110, 200, DV_ROT);
    for (const wchar_t* t : { L"not turned", L"90° right", L"180°", L"90° left" }) SendMessageW(devRot, CB_ADDSTRING, 0, (LPARAM)t);
    SendMessageW(devRot, CB_SETCURSEL, (WPARAM)c.rot.load(), 0);
    y += 34;
    if (devCtls.empty()) { mk(L"STATIC", name.empty() ? L"The device is not open yet." : L"This device has no camera controls Windows can set.", 0, 14, y, 560, 20, 0); y += 30; }
    const int rows = ((int)std::min<size_t>(devCtls.size(), 32) + 1) / 2;
    for (size_t i = 0; i < devCtls.size() && i < 32; i++) {   // two columns: a name and value, Auto, the slider under them
        const Ctl& x = devCtls[i];
        const int col = (int)i / std::max(rows, 1), cx = 14 + col * 290, cy = y + ((int)i % std::max(rows, 1)) * 50;
        devLb[i] = mk(L"STATIC", ctlText(x).c_str(), 0, cx, cy, 210, 18, 0);
        devAu[i] = mk(L"BUTTON", L"Auto", WS_TABSTOP | BS_AUTOCHECKBOX, cx + 212, cy - 2, 60, 20, DV_AU + (int)i);
        if (!(x.caps & 1)) EnableWindow(devAu[i], FALSE);
        SendMessageW(devAu[i], BM_SETCHECK, x.flags & 1 ? BST_CHECKED : BST_UNCHECKED, 0);
        devSl[i] = mk(TRACKBAR_CLASSW, L"", WS_TABSTOP | TBS_NOTICKS, cx - 8, cy + 18, 286, 26, DV_SL + (int)i);
        const long st = std::max(1L, x.stepv);
        SendMessageW(devSl[i], TBM_SETRANGEMIN, FALSE, 0); SendMessageW(devSl[i], TBM_SETRANGEMAX, FALSE, (x.hi - x.lo) / st);
        SendMessageW(devSl[i], TBM_SETPOS, TRUE, (x.val - x.lo) / st);
        if (x.flags & 1) EnableWindow(devSl[i], FALSE);
    }
    y += rows * 50 + 8;
    mk(L"STATIC", L"Saved for this device (in hdmiview.ini) and set again whenever it opens.", 0, 14, y + 4, 400, 20, 0);
    mk(L"BUTTON", L"Defaults", WS_TABSTOP, 410, y, 80, 28, DV_DEF);
    mk(L"BUTTON", L"Close", WS_TABSTOP | BS_DEFPUSHBUTTON, 500, y, 80, 28, IDOK);
    themeWindow(devw);
    y += 40;
    RECT r = { 0, 0, z(594), z(y) };
    AdjustWindowRectExForDpi(&r, WS_POPUPWINDOW | WS_CAPTION, FALSE, WS_EX_TOOLWINDOW, (UINT)d);
    SetWindowPos(devw, nullptr, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}
static void openDevice(Capture* c) {
    if (devw && devFor == c) { SetForegroundWindow(devw); return; }
    if (devw) DestroyWindow(devw);
    const int d = dpi();
    NONCLIENTMETRICSW nc{};
    nc.cbSize = sizeof nc;
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof nc, &nc, 0, (UINT)d);
    if (devFont) DeleteObject(devFont);
    devFont = CreateFontIndirectW(&nc.lfMessageFont);
    RECT p;
    GetWindowRect(wnd, &p);
    devFor = c; devGen = -1;
    devw = CreateWindowExW(WS_EX_TOOLWINDOW, L"hdmiviewDevice", L"Device settings", WS_POPUPWINDOW | WS_CAPTION | WS_VISIBLE, p.left + MulDiv(40, d, 96), p.top + MulDiv(40, d, 96),
                           100, 100, wnd, nullptr, GetModuleHandleW(nullptr), nullptr);
    buildDevice();
    SetTimer(devw, 1, 500, nullptr);
}
// The theme changed: a list made before keeps half of the old one (its chosen row white on white), so the windows
// with lists are made again where they were
static void reopenLists() {
    const auto again = [](HWND& h, auto open) {
        if (!h) return;
        RECT r;
        GetWindowRect(h, &r);
        DestroyWindow(h);
        open();
        if (h) SetWindowPos(h, nullptr, r.left, r.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    };
    Capture* const c = devFor;
    again(vid, [] { openVideo(); });
    again(devw, [c] { openDevice(c); });
}
static HWND aboutw;                             // (a window of its own: a message box is always light)
static LRESULT CALLBACK aboutProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (LRESULT r; themed(h, m, w, l, r)) return r;
    switch (m) {
    case WM_COMMAND: if (LOWORD(w) == IDOK || LOWORD(w) == IDCANCEL) DestroyWindow(h); return 0;
    case WM_CLOSE: DestroyWindow(h); return 0;
    case WM_DESTROY: aboutw = nullptr; return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
static void about() {
    if (aboutw) { SetForegroundWindow(aboutw); return; }
    const int d = dpi();
    auto z = [d](int v) { return MulDiv(v, d, 96); };
    RECT r = { 0, 0, z(440), z(236) }, p;
    AdjustWindowRectExForDpi(&r, WS_POPUPWINDOW | WS_CAPTION, FALSE, WS_EX_TOOLWINDOW, (UINT)d);
    GetWindowRect(wnd, &p);
    const HINSTANCE hi = GetModuleHandleW(nullptr);
    aboutw = CreateWindowExW(WS_EX_TOOLWINDOW, L"hdmiviewAbout", L"About HDMI Viewer", WS_POPUPWINDOW | WS_CAPTION | WS_VISIBLE, p.left + z(60), p.top + z(80), r.right - r.left, r.bottom - r.top, wnd, nullptr, hi, nullptr);
    static HFONT f;
    NONCLIENTMETRICSW nc{};
    nc.cbSize = sizeof nc;
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof nc, &nc, 0, (UINT)d);
    if (f) DeleteObject(f);
    f = CreateFontIndirectW(&nc.lfMessageFont);
    HWND k = CreateWindowExW(0, L"STATIC", nullptr, WS_CHILD | WS_VISIBLE | SS_ICON, z(16), z(16), 0, 0, aboutw, nullptr, hi, nullptr);
    SendMessageW(k, STM_SETICON, (WPARAM)LoadIconW(hi, MAKEINTRESOURCEW(1)), 0);
    k = CreateWindowExW(0, L"STATIC", L"HDMI Viewer " VERSION L"\n\nShows, measures and records USB HDMI capture devices and webcams.\n\nWith sticks built on MacroSilicon's MS2109 it also reads what comes in at the HDMI socket, and follows it.\n\n"
                        L"Settings: hdmiview.ini, beside the program. Pictures and videos: the captures folder.", WS_CHILD | WS_VISIBLE, z(64), z(16), z(362), z(168), aboutw, nullptr, hi, nullptr);
    SendMessageW(k, WM_SETFONT, (WPARAM)f, 0);
    k = CreateWindowExW(0, L"BUTTON", L"OK", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, z(336), z(194), z(90), z(28), aboutw, (HMENU)(UINT_PTR)IDOK, hi, nullptr);
    SendMessageW(k, WM_SETFONT, (WPARAM)f, 0);
    themeWindow(aboutw);
    SetFocus(k);
}
static void playFile(const std::wstring& f) {
    if (rec.on) record();
    frozen = false; still.reset();
    play.wnd = wnd;
    play.start(f);
    say(L"Playing " + f.substr(f.find_last_of(L"\\/") + 1) + L".  Space pauses, , and . step a frame, arrows jump, Esc goes back to live.", 5000);
}
static void openVideoFile() {
    wchar_t name[MAX_PATH] = L"";
    OPENFILENAMEW o{};
    o.lStructSize = sizeof o; o.hwndOwner = wnd; o.lpstrFile = name; o.nMaxFile = MAX_PATH;
    o.lpstrFilter = L"Videos (mp4, mkv, mov, avi, wmv)\0*.mp4;*.m4v;*.mkv;*.mov;*.avi;*.wmv\0Everything\0*.*\0";
    o.lpstrInitialDir = shots.c_str(); o.lpstrTitle = L"Play a video"; o.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&o)) playFile(name);
}
static void command(int id) {
    bool shape = false;
    if (id >= ID_LAYOUT && id < ID_LAYOUT + 4) { quickLayout(id - ID_LAYOUT); sceneSave(); InvalidateRect(wnd, nullptr, FALSE); return; }
    if (id >= ID_CANVAS && id < ID_CANVAS + 5) {
        static const int CS[][2] = { { 1280, 720 }, { 1920, 1080 }, { 2560, 1440 }, { 3840, 2160 }, { 768, 576 } };
        if (rec.on) { say(L"Stop the recording first: it keeps its size"); return; }
        { std::lock_guard<std::mutex> l(scene.m); scene.cw = CS[id - ID_CANVAS][0]; scene.ch = CS[id - ID_CANVAS][1]; }
        sceneSave(); if (set_.fit) fitWindow(); return;
    }
    if (id >= ID_RATE && id < ID_RATE + 4) { if (rec.on) { say(L"Stop the recording first"); return; } { std::lock_guard<std::mutex> l(scene.m); scene.fps = (const int[]) { 25, 30, 50, 60 }[id - ID_RATE]; } sceneSave(); return; }
    if (id >= ID_BG && id < ID_BG + 4) { { std::lock_guard<std::mutex> l(scene.m); scene.bg = (const uint32_t[]) { 0x000000, 0x202024, 0x00B140, 0x0047BB }[id - ID_BG]; } sceneSave(); return; }
    if (id >= ID_ADDDEV && id < ID_ADDDEV + 50) {
        auto devs = listDevices();
        if ((size_t)(id - ID_ADDDEV) < devs.size()) { if (!scene.on) sceneOn(true); addLayer(devs[(size_t)(id - ID_ADDDEV)]); }
        return;
    }
    if (id >= ID_DEV && id < ID_DEV + 1000) {
        std::lock_guard<std::mutex> l(cap.m);
        if ((size_t)(id - ID_DEV) < cap.devices.size()) { cap.wantLink = cap.devices[(size_t)(id - ID_DEV)].link; cap.reopen = true; }
    } else if (id >= ID_MODE && id < ID_MODE + 1000) {
        std::lock_guard<std::mutex> l(cap.m);
        if ((size_t)(id - ID_MODE) < cap.modes.size()) { auto& x = cap.modes[(size_t)(id - ID_MODE)]; cap.wantW = x.w; cap.wantH = x.h; cap.wantFps = x.fps; cap.wantSub = x.sub; cap.follow = false; cap.reopen = true; cap.saveCfg(); }
    } else if (id >= ID_SHAPE && id < ID_SHAPE + SHAPES) { set_.shape = id - ID_SHAPE; shape = true; say(std::wstring(L"Shape: ") + SHAPE_NAME[set_.shape]); }
    else if (id >= ID_ZOOM && id < ID_ZOOM + ZOOMS) { set_.zoom = id - ID_ZOOM; shape = true; say(ZOOM_NAME[set_.zoom]); }
    else switch (id) {
    case ID_AUTO: { std::lock_guard<std::mutex> l(cap.m); cap.wantLink.clear(); cap.reopen = true; break; }
    case ID_FOLLOW: { std::lock_guard<std::mutex> l(cap.m); cap.follow = !cap.follow; cap.reopen = true; cap.saveCfg(); }
        say(cap.follow ? L"The capture size follows the input" : L"The capture size stays as chosen"); break;
    case ID_SMOOTH: set_.smooth ^= 1; say(set_.smooth ? L"Smooth scaling" : L"Sharp scaling"); break;
    case ID_CROP: set_.crop ^= 1; if (const FrameP f = current(); f && set_.crop) findBorders(*f, true); shape = true; say(set_.crop ? L"Black borders cropped" : L"The whole picture"); break;
    case ID_ROT: set_.rot = (set_.rot + 1) & 3; shape = true; break;
    case ID_FLIPH: set_.fliph ^= 1; break;
    case ID_FLIPV: set_.flipv ^= 1; break;
    case ID_TOP: set_.top ^= 1; if (!full) SetWindowPos(wnd, set_.top ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE); say(set_.top ? L"Always on top" : L"No longer on top"); break;
    case ID_BAR: set_.bar ^= 1; shape = true; break;
    case ID_CTL: set_.ctl ^= 1; shape = true; break;
    case ID_VOLPOP: volOpen = !volOpen; break;
    case ID_DEVSET: if (scene.on) { command(ID_LDEV); return; } openDevice(&cap); return;
    case ID_SCENE: if (playing) command(ID_STOPPLAY); sceneOn(!scene.on); return;
    case ID_EDIT: if (!scene.on) sceneOn(true); editing = !editing; if (editing && !viewPlain) say(L"Turn and flip the view back first (Picture menu): the layout is edited as it is recorded"); break;
    case ID_ADDMENU: popAt(0); return;
    case ID_LAYMENU: popAt(1); return;
    case ID_LDEV: case ID_LFRONT: case ID_LBACK: case ID_LFIT: case ID_LFILL: case ID_LSHARP: case ID_LSTRETCH: case ID_LMUTE: case ID_LVOLUP: case ID_LVOLDN: case ID_LREMOVE: {
        const int i = menuLayer < 0 ? sel : menuLayer;   // (a picture's menu, else the chosen one)
        menuLayer = -1;
        if (id == ID_LREMOVE) { removeLayer(i); break; }
        Capture* c = nullptr;
        {
            std::lock_guard<std::mutex> l(scene.m);
            if (i < 0 || i >= (int)scene.layers.size()) { if (id == ID_LDEV) say(L"Click a picture first (E: edit the layout), or right click one"); return; }
            Layer& y = scene.layers[(size_t)i];
            if (id == ID_LDEV) c = scene.src(y.link);
            if (id == ID_LFRONT) { Layer t = y; scene.layers.erase(scene.layers.begin() + i); scene.layers.push_back(t); sel = (int)scene.layers.size() - 1; }
            if (id == ID_LBACK) { Layer t = y; scene.layers.erase(scene.layers.begin() + i); scene.layers.insert(scene.layers.begin(), t); sel = 0; }
            if (id == ID_LFIT) fitIn(y, y.x, y.y, y.w, y.h, layerShape(y));
            if (id == ID_LFILL) fitIn(y, 0, 0, 1, 1, layerShape(y));
            if (id == ID_LSHARP) y.sharp ^= 1;
            if (id == ID_LSTRETCH) y.stretch ^= 1;
            if (id == ID_LMUTE) y.mute ^= 1;
            if (id == ID_LVOLUP || id == ID_LVOLDN) y.vol = std::clamp(y.vol + (id == ID_LVOLUP ? 10 : -10), 0, 200);
        }
        if (c) openDevice(c);
        sceneSave();
        break;
    }
    case ID_FIT: set_.fit ^= 1; shape = true; break;
    case ID_LEVELS: set_.levels ^= 1; say(set_.levels ? L"Levels widened" : L"Levels as sent"); break;
    case ID_NEUTRAL: resetAll(); shape = true; say(L"Back to normal"); break;
    case ID_MUTE: set_.mute ^= 1; snd.mute = set_.mute != 0; say(set_.mute ? L"Sound off" : L"Sound on"); break;
    case ID_LOUDER: case ID_QUIETER: set_.volume = std::clamp(set_.volume + (id == ID_LOUDER ? 10 : -10), 0, 200); snd.volume = set_.volume; say(fmt(L"Volume %d%%", set_.volume)); break;
    case ID_FREEZE: if (playing) { command(ID_PAUSE); return; } frozen = !frozen; still = frozen ? current() : nullptr; InvalidateRect(wnd, nullptr, FALSE); return;
    case ID_REC: record(); return;
    case ID_HOME: if (playing) play.seekTo = 0; return;
    case ID_PLAY: openVideoFile(); return;
    case ID_STOPPLAY: if (playing) { if (rec.on) record(); play.stop(); InvalidateRect(wnd, nullptr, FALSE); say(L"The live picture"); if (set_.fit) fitWindow(); } return;
    case ID_PAUSE: if (playing) { if (play.ended) { play.paused = false; play.seekTo = 0; } else play.paused = !play.paused; InvalidateRect(wnd, nullptr, FALSE); } return;
    case ID_NEXTF: if (playing) { play.paused = true; play.step = play.step + 1; } return;
    case ID_PREVF: if (playing) { play.paused = true; play.seekTo = std::max<LONGLONG>(0, play.at() - play.frameLen()); } return;
    case ID_BACK5: case ID_FWD5: if (playing) { play.seekTo = std::max<LONGLONG>(0, play.at() + (id == ID_FWD5 ? 1 : -1) * (GetKeyState(VK_CONTROL) < 0 ? 600000000LL : GetKeyState(VK_SHIFT) < 0 ? 10000000LL : 50000000LL)); } return;
    case ID_GIF: gifKey(); return;
    case ID_ADJ: openAdjust(); return;
    case ID_VIDEO: openVideo(); return;
    case ID_SHOT: screenshot(); return;
    case ID_SHOTV: screenshotView(); return;
    case ID_COPY: copyPicture(); return;
    case ID_FOLDER: CreateDirectoryW(shots.c_str(), nullptr); ShellExecuteW(wnd, L"open", shots.c_str(), nullptr, nullptr, SW_SHOW); return;
    case ID_FULL: toggleFull(); return;
    case ID_SIZE: fitWindow(true); return;
    case ID_HELP: helpOn = !helpOn; InvalidateRect(wnd, nullptr, FALSE); return;
    case ID_ABOUT: about(); return;
    case ID_EXIT: PostMessageW(wnd, WM_CLOSE, 0, 0); return;
    default: return;
    }
    save();
    if (shape && set_.fit) fitWindow();
    InvalidateRect(wnd, nullptr, FALSE);
}
// another copy of the program asking (a command line): "grab|path", "view|path", "watch|secs|report|worst", "list|path", "do|name"
static bool request(const std::wstring& q) {
    std::vector<std::wstring> a(1);
    for (wchar_t c : q) if (c == L'|') a.emplace_back(); else a.back() += c;
    a.resize(4);
    if (a[0] == L"grab") { const FrameP f = current(); return f && savePng(a[1], *f); }
    if (a[0] == L"view") { RECT c; GetClientRect(wnd, &c); Frame o; return viewFrame(o, c.right, c.bottom, true) && savePng(a[1], o); }
    if (a[0] == L"list") return saveText(a[1], deviceReport());
    if (a[0] == L"play") { if (GetFileAttributesW(a[1].c_str()) == INVALID_FILE_ATTRIBUTES) return false; playFile(a[1]); return true; }
    if (a[0] == L"seek") { if (!playing) return false; play.seekTo = (LONGLONG)(_wtof(a[1].c_str()) * 1e7); return true; }
    if (a[0] == L"set") {                       // a setting by its name in hdmiview.ini, as from its window
        for (auto& s : SAVED) if (a[1] == s.name) { set_.*s.v = std::clamp(_wtoi(a[2].c_str()), s.lo, s.hi); save(); if (s.v == &Settings::theme) readTheme(); if (vid) showVideo(); if (adj) showSliders(); InvalidateRect(wnd, nullptr, FALSE); return true; }
        return false;
    }
    if (a[0] == L"do") { for (auto& d : DO) if (a[1] == d.name) { PostMessageW(wnd, WM_COMMAND, (WPARAM)d.id, 0); return true; } return false; }
    if (a[0] == L"frames") {                    // a[1] seconds: every frame that differs from the one before, as PNGs named by their ms
        if (clip.on || clip.busy) return false;
        clip.start(false, _wtof(a[1].c_str()));
        std::thread([a] {
            CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            const ULONGLONG till = GetTickCount64() + (ULONGLONG)(_wtof(a[1].c_str()) * 1000);
            while (GetTickCount64() < till && clip.on) Sleep(20);
            double end = 0;
            const auto v = clip.take(end);
            CreateDirectoryW(a[2].c_str(), nullptr);
            for (auto& s : v) savePng(a[2] + fmt(L"\\%05d.png", (int)std::lround(s.t * 1000)), *s.f);
            saveText(a[2] + L"\\done.txt", fmt(L"%d frames in %.1f s\n", (int)v.size(), end));
            CoUninitialize();
        }).detach();
        return true;
    }
    if (a[0] == L"watch") { std::thread([a] { CoInitializeEx(nullptr, COINIT_MULTITHREADED); watch(std::clamp(_wtoi(a[1].c_str()), 1, 600), a[2], a[3]); CoUninitialize(); }).detach(); return true; }
    return false;
}
static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (LRESULT r; themedBar(h, m, w, l, r)) return r;
    switch (m) {
    case WM_APP:
        if (w == 2) {                           // the first picture, or the first of another size
            static UINT32 fw, fh;
            if (const FrameP f = current(); f && (f->w != fw || f->h != fh)) { fw = f->w; fh = f->h; if (set_.fit) fitWindow(); }
        }
        if (w == 3) {                           // the input changed
            Input i;
            { std::lock_guard<std::mutex> li(cap.m); i = cap.input; }
            if (i.known && i.signal) say(L"Input: " + inputText(i));
            if (set_.fit) fitWindow();
        }
        if (w == 2 && set_.crop && !frozen) if (const FrameP f = current(); f && f->n / 6 != autoAt) {   // (ten times a second)
            autoAt = f->n / 6;
            if (findBorders(*f) && set_.fit) fitWindow();
        }
        if (w == 4) record(true);
        if (w == 5) { auto* s = (std::wstring*)l; say(*s, 4000); delete s; return 0; }
        if (w == 2 && clip.gif && !clip.on && !clip.busy && !clip.shots.empty()) gifKey();   // (30 seconds up)
        if (!IsIconic(h)) InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_PAINT: paint(); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_CREATE: themeWindow(h); return 0;
    case WM_SETTINGCHANGE: if (w == SPI_SETHIGHCONTRAST || (l && !lstrcmpiW((const wchar_t*)l, L"ImmersiveColorSet"))) readTheme(); break;
    case WM_SIZE: InvalidateRect(h, nullptr, FALSE); return 0;
    case WM_GETMINMAXINFO: ((MINMAXINFO*)l)->ptMinTrackSize = { 320, 240 }; return 0;
    case WM_DPICHANGED: { const RECT* r = (const RECT*)l; SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE); return 0; }
    case WM_INITMENUPOPUP: for (HMENU p : pops) if ((HMENU)w == p) fillMenu(p); return 0;
    case WM_TIMER:
        if (full && GetTickCount64() - mouseAt > 2000) { POINT p; GetCursorPos(&p); if (WindowFromPoint(p) == h && GetForegroundWindow() == h) SetCursor(nullptr); }
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_MOUSEMOVE: {
        static LPARAM was;
        if (l != was) {
            was = l;
            const bool hid = full && set_.ctl && GetTickCount64() - mouseAt >= 2500;
            mouseAt = GetTickCount64();
            hover = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
            if (dragging) seekAt(hover.x);
            if (volDrag) volumeAt((float)hover.y);
            if (drag.mode) { editMove((float)hover.x, (float)hover.y, GetKeyState(VK_SHIFT) < 0, GetKeyState(VK_MENU) < 0); InvalidateRect(h, nullptr, FALSE); }
            RECT c; GetClientRect(h, &c);
            static bool inBar;
            const bool now = hover.y >= c.bottom - statusHeight() - ctlHeight() - 40 * dpi() / 96;
            if (now || inBar || hid) InvalidateRect(h, nullptr, FALSE);
            inBar = now;
            TRACKMOUSEEVENT te = { sizeof te, TME_LEAVE, h, 0 }; TrackMouseEvent(&te);
        }
        return 0;
    }
    case WM_MOUSELEAVE: hover = { -1, -1 }; InvalidateRect(h, nullptr, FALSE); return 0;
    case WM_SETCURSOR: if (full && LOWORD(l) == HTCLIENT && GetTickCount64() - mouseAt > 2000) { SetCursor(nullptr); return TRUE; } break;
    case WM_COMMAND: command(LOWORD(w)); return 0;
    case WM_CONTEXTMENU: {
        POINT p = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        if (l == -1) { p = { 20, 20 }; ClientToScreen(h, &p); }
        if (scene.on && !playing && l != -1) {  // on a picture of the scene: that picture's menu
            POINT q = p; ScreenToClient(h, &q);
            double cx, cy; int i = -1;
            if (toCanvas((float)q.x, (float)q.y, cx, cy)) { std::lock_guard<std::mutex> ls(scene.m); i = layerAt(cx, cy); }
            if (i >= 0) { sel = i; InvalidateRect(h, nullptr, FALSE); layerMenu(i, p.x, p.y); return 0; }
        }
        contextMenu(p.x, p.y);
        return 0;
    }
    case WM_LBUTTONDBLCLK: case WM_LBUTTONDOWN: {
        const float x = (float)GET_X_LPARAM(l), y = (float)GET_Y_LPARAM(l);
        auto in = [x, y](const D2D1_RECT_F& r) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; };
        if (volOpen && ctlShown()) {
            if (in(volMute)) { command(ID_MUTE); InvalidateRect(h, nullptr, FALSE); return 0; }
            if (in(volPanel)) { if (y >= volTrack.top - 10 && y < volTrack.bottom + 10) { volDrag = true; SetCapture(h); volumeAt(y); InvalidateRect(h, nullptr, FALSE); } return 0; }
            if (!in(volBtn)) { volOpen = false; save(); InvalidateRect(h, nullptr, FALSE); }   // (a click elsewhere closes it, and does its own thing)
        }
        if (ctlShown()) {
            for (auto& b : btns) if (x >= b.r.left && x < b.r.right && y >= b.r.top && y < b.r.bottom) { command(b.id); InvalidateRect(h, nullptr, FALSE); return 0; }
            if (playing && x >= tline.left - 6 && x < tline.right + 6 && y >= tline.top && y < tline.bottom) { dragging = true; SetCapture(h); seekAt((int)x); InvalidateRect(h, nullptr, FALSE); return 0; }
            RECT c; GetClientRect(h, &c);
            if (y >= c.bottom - statusHeight() - ctlHeight()) return 0;   // (the bar itself)
        }
        if (scene.on && !playing && editing && m == WM_LBUTTONDOWN && editDown(x, y)) { if (drag.mode) SetCapture(h); InvalidateRect(h, nullptr, FALSE); return 0; }
        if (m == WM_LBUTTONDBLCLK) toggleFull(); else if (helpOn) command(ID_HELP);
        return 0;
    }
    case WM_LBUTTONUP: if (dragging || volDrag) { dragging = volDrag = false; ReleaseCapture(); save(); } if (drag.mode) { drag.mode = 0; ReleaseCapture(); sceneSave(); } return 0;
    case WM_MOUSEWHEEL: {                       // over the volume button or its pop-up: the volume
        POINT p = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        ScreenToClient(h, &p);
        const float x = (float)p.x, y = (float)p.y;
        auto in = [x, y](const D2D1_RECT_F& r) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; };
        if (ctlShown() && (in(volBtn) || in(volPanel))) {
            setVolume(set_.volume + (GET_WHEEL_DELTA_WPARAM(w) > 0 ? 5 : -5));
            save(); InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        break;
    }
    case WM_KEYDOWN: {
        const bool shift = GetKeyState(VK_SHIFT) < 0, ctrl = GetKeyState(VK_CONTROL) < 0;
        static const struct { WPARAM k; int id; } K[] = {
            { '1', ID_SHAPE + SH_AUTO }, { '2', ID_SHAPE + SH_43 }, { '3', ID_SHAPE + SH_169 }, { '4', ID_SHAPE + SH_SENT }, { '5', ID_SHAPE + SH_STRETCH }, { 'B', ID_CROP }, { 'M', ID_SMOOTH },
            { 'A', ID_ADJ }, { 'W', ID_SIZE }, { 'T', ID_TOP }, { 'I', ID_BAR }, { 'K', ID_CTL }, { 'D', ID_DEVSET }, { 'Q', ID_SCENE }, { 'E', ID_EDIT }, { 'L', ID_LEVELS }, { 'R', ID_REC }, { 'G', ID_GIF }, { VK_SPACE, ID_FREEZE }, { 'O', ID_ROT }, { 'H', ID_FLIPH }, { 'V', ID_FLIPV },
            { 'N', ID_MUTE }, { VK_ADD, ID_LOUDER }, { VK_OEM_PLUS, ID_LOUDER }, { VK_SUBTRACT, ID_QUIETER }, { VK_OEM_MINUS, ID_QUIETER }, { 'F', ID_FOLLOW }, { VK_F11, ID_FULL }, { VK_F1, ID_HELP } };
        if (ctrl) { if (w == 'C') command(ID_COPY); if (w == 'S') command(ID_SHOT); if (w == 'O') command(ID_PLAY); if (playing && (w == VK_LEFT || w == VK_RIGHT)) command(w == VK_RIGHT ? ID_FWD5 : ID_BACK5); return 0; }
        if (w == 'S') command(shift ? ID_SHOTV : ID_SHOT);
        else if (w == 'R' && shift) command(ID_VIDEO);
        else if (w == 'Z') command(ID_ZOOM + (set_.zoom + 1) % ZOOMS);
        else if (w == VK_ESCAPE) { if (helpOn) command(ID_HELP); else if (playing) command(ID_STOPPLAY); else if (editing) { editing = false; sceneSave(); InvalidateRect(h, nullptr, FALSE); } else if (full) toggleFull(); }
        else if (w == 'P' || (ctrl && w == 'O')) command(ID_PLAY);
        else if (playing && (w == VK_OEM_PERIOD || w == VK_OEM_COMMA)) command(w == VK_OEM_PERIOD ? ID_NEXTF : ID_PREVF);
        else if (playing && (w == VK_LEFT || w == VK_RIGHT)) command(w == VK_RIGHT ? ID_FWD5 : ID_BACK5);
        else if (playing && w == VK_HOME) command(ID_HOME);
        else if (scene.on && editing && sel >= 0 && (w == VK_LEFT || w == VK_RIGHT || w == VK_UP || w == VK_DOWN || w == VK_DELETE)) {
            if (w == VK_DELETE) { removeLayer(sel); return 0; }
            std::lock_guard<std::mutex> ls(scene.m);
            if (sel < (int)scene.layers.size()) {   // a dot (Shift: ten) on the canvas
                Layer& y = scene.layers[(size_t)sel];
                const double k = shift ? 10 : 1;
                if (w == VK_LEFT) y.x -= k / scene.cw;
                else if (w == VK_RIGHT) y.x += k / scene.cw;
                else if (w == VK_UP) y.y -= k / scene.ch;
                else y.y += k / scene.ch;
            }
        }
        else for (auto& k : K) if (k.k == w) { command(k.id); break; }
        return 0;
    }
    case WM_SYSKEYDOWN: if (w == VK_RETURN) { toggleFull(); return 0; } break;   // (Alt+Enter)
    case WM_SYSCHAR: if (w == VK_RETURN) return 0; break;
    case WM_DROPFILES: {
        wchar_t f[MAX_PATH];
        if (DragQueryFileW((HDROP)w, 0, f, MAX_PATH)) playFile(f);
        DragFinish((HDROP)w);
        return 0;
    }
    case WM_COPYDATA: {
        const COPYDATASTRUCT* c = (const COPYDATASTRUCT*)l;
        if (c->dwData != 0x56484455 || c->cbData < 2) return 0;
        return request(std::wstring((const wchar_t*)c->lpData, c->cbData / 2)) ? 1 : 0;
    }
    case WM_CLOSE:
        if (full) toggleFull();
        if (rec.on) rec.stop();
        if (playing) play.stop();
        if (scene.on) { comp.stop(); mixer.stop(); std::lock_guard<std::mutex> ls(scene.m); for (auto& c : scene.srcs) c->stop(); }
        { WINDOWPLACEMENT p = { sizeof p, 0, 0, {}, {}, {} }; GetWindowPlacement(h, &p); const RECT& r = p.rcNormalPosition; set_.x = r.left; set_.y = r.top; set_.w = r.right - r.left; set_.h = r.bottom - r.top; }
        save();
        DestroyWindow(h);
        return 0;
    case WM_DESTROY: cap.wnd = nullptr; PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI wWinMain(HINSTANCE hi, HINSTANCE, PWSTR, int show) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_FULL);
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring dir = self;
    dir.resize(dir.find_last_of(L'\\'));
    ini = dir + L"\\hdmiview.ini";
    shots = dir + L"\\captures";
    load();
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    auto full_ = [](const wchar_t* p) { wchar_t b[MAX_PATH]; GetFullPathNameW(p, MAX_PATH, b, nullptr); return std::wstring(b); };
    std::wstring q, rep, path, openFirst;
    int secs = 0;
    const std::wstring a1 = argc >= 3 ? argv[1] : L"";
    if (a1 == L"--grab" || a1 == L"--list" || a1 == L"--view") { path = full_(argv[2]); q = a1.substr(2) + L"|" + path; }
    else if (a1 == L"--frames" && argc >= 4) q = std::wstring(L"frames|") + argv[2] + L"|" + full_(argv[3]);
    else if (a1 == L"--do") q = std::wstring(L"do|") + argv[2];
    else if (a1 == L"--play" || a1 == L"--seek") q = a1.substr(2) + L"|" + (a1 == L"--play" ? full_(argv[2]) : std::wstring(argv[2]));
    else if (a1 == L"--set" && argc >= 4) q = std::wstring(L"set|") + argv[2] + L"|" + argv[3];
    else if (a1 == L"--watch" && argc >= 4) {
        secs = std::clamp(_wtoi(argv[2]), 1, 600); rep = full_(argv[3]);
        q = fmt(L"watch|%d|", secs) + rep + L"|" + (argc >= 5 ? full_(argv[4]) : L"");
    }
    if (argc == 2 && argv[1][0] != L'-' && GetFileAttributesW(argv[1]) != INVALID_FILE_ATTRIBUTES) { openFirst = full_(argv[1]); q = L"play|" + openFirst; }
    HWND o = FindWindowW(L"hdmiview", nullptr);
    if (!o && q.compare(0, 5, L"play|") == 0) q.clear();   // (no viewer open: this one opens, then plays it)
    if (!q.empty()) {
        if (!rep.empty()) DeleteFileW(rep.c_str());
        if (o) {                                // a viewer is open: it has the device
            COPYDATASTRUCT c = { 0x56484455, (DWORD)(q.size() * 2), (void*)q.c_str() };
            DWORD_PTR r = 0;
            SendMessageTimeoutW(o, WM_COPYDATA, 0, (LPARAM)&c, SMTO_NORMAL, 10000, &r);
            for (int i = 0; secs && r && i < secs * 10 + 50 && GetFileAttributesW(rep.c_str()) == INVALID_FILE_ATTRIBUTES; i++) Sleep(100);
            return r ? 0 : 1;
        }
        if (a1 == L"--view" || a1 == L"--do" || a1 == L"--frames" || a1 == L"--set" || a1 == L"--seek") return 1;
        if (a1 == L"--play") { q.clear(); openFirst = path.empty() ? full_(argv[2]) : path; }
        cap.start();
        for (int i = 0; i < 120; i++) { Sleep(100); if (const FrameP f = current(); f && f->n >= 15) break; }   // (the first few are often black)
        const FrameP f = current();
        const bool ok = secs ? watch(secs, rep, argc >= 5 ? full_(argv[4]) : L"") : a1 == L"--grab" ? f && savePng(path, *f) : saveText(path, deviceReport());
        cap.stop();
        return ok ? 0 : 1;
    }
    if (o) { if (IsIconic(o)) ShowWindow(o, SW_RESTORE); SetForegroundWindow(o); return 0; }

    INITCOMMONCONTROLSEX ic = { sizeof ic, ICC_BAR_CLASSES | ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&ic);
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2.out())) || FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)dw.out()))) {
        MessageBoxW(nullptr, L"Direct2D will not start on this PC.", L"HDMI Viewer", MB_OK | MB_ICONERROR);
        return 1;
    }
    HICON icon = LoadIconW(hi, MAKEINTRESOURCEW(1));
    WNDCLASSEXW wc = { sizeof wc, CS_DBLCLKS, proc, 0, 0, hi, icon, LoadCursorW(nullptr, IDC_ARROW), nullptr, nullptr, L"hdmiview", icon };
    RegisterClassExW(&wc);
    WNDCLASSEXW wa = { sizeof wa, 0, adjProc, 0, 0, hi, icon, LoadCursorW(nullptr, IDC_ARROW), (HBRUSH)(COLOR_BTNFACE + 1), nullptr, L"hdmiviewAdjust", nullptr };
    RegisterClassExW(&wa);
    wa.lpfnWndProc = vidProc; wa.lpszClassName = L"hdmiviewVideo";
    RegisterClassExW(&wa);
    wa.lpfnWndProc = devProc; wa.lpszClassName = L"hdmiviewDevice";
    RegisterClassExW(&wa);
    wa.lpfnWndProc = aboutProc; wa.lpszClassName = L"hdmiviewAbout";
    RegisterClassExW(&wa);
    readTheme();
    makeMenus();
    if (set_.x != CW_USEDEFAULT) {              // (a monitor gone since: where Windows likes)
        const RECT r = { set_.x, set_.y, set_.x + set_.w, set_.y + set_.h };
        if (!MonitorFromRect(&r, MONITOR_DEFAULTTONULL)) set_.x = set_.y = CW_USEDEFAULT;
    }
    wnd = CreateWindowExW(0, L"hdmiview", L"HDMI Viewer", WS_OVERLAPPEDWINDOW, set_.x, set_.x == CW_USEDEFAULT ? 0 : set_.y, set_.w, set_.h, nullptr, barMenu, hi, nullptr);
    if (set_.top) SetWindowPos(wnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
    ShowWindow(wnd, show);
    cap.wnd = wnd;
    sceneLoad();
    if (GetPrivateProfileIntW(L"scene", L"on", 0, ini.c_str())) sceneOn(true); else cap.start();
    DragAcceptFiles(wnd, TRUE);
    if (!openFirst.empty()) playFile(openFirst);
    snd.start();
    SetTimer(wnd, 1, 500, nullptr);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (adj && IsDialogMessageW(adj, &msg)) continue;
        if (vid && IsDialogMessageW(vid, &msg)) continue;
        if (devw && IsDialogMessageW(devw, &msg)) continue;
        if (aboutw && IsDialogMessageW(aboutw, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    std::thread([] { Sleep(4000); ExitProcess(0); }).detach();   // (a device that never answers must not keep the program)
    snd.stop();
    cap.stop();
    bmp.reset(); rt.reset(); d2.reset(); dw.reset();
    MFShutdown();
    return 0;
}
