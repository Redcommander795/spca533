// spca533vcam.dll: Media-Foundation-Quelle fuer eine virtuelle Kamera (Windows 11).
//
// Die DLL hat zwei Aufgaben:
//  1. Sie ist die Kamera-Quelle (COM-Klasse), die der Windows-Dienst "Frame Server"
//     laedt, sobald eine App die Kamera oeffnet. Die Bilder (NV12, 464x480) bekommt
//     sie ueber die Named Pipe \\.\pipe\spca533vcam von spca533-cam.exe.
//  2. Sie exportiert SpcaVCamStart/SpcaVCamStop, mit denen spca533-cam.exe die
//     Kamera fuer die Dauer des Programms anmeldet (MFCreateVirtualCamera).
//
// Ungetestet: bei Problemen siehe %ProgramData%\spca533-cam\log\vcam.log
// Lizenz: MIT-aehnlich fuer diesen Teil, Konzept nach Microsofts Virtual-Camera-Doku.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <unknwn.h>
#include <timeapi.h>
#include <sddl.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mferror.h>
#include <mfvirtualcamera.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

// ------------------------------------------------------------- Konstanten --

// {7C3B1E52-4D0A-4B8E-9C61-5A2E8F0D3B97}
static const GUID CLSID_Spca533VCam = {0x7c3b1e52, 0x4d0a, 0x4b8e, {0x9c, 0x61, 0x5a, 0x2e, 0x8f, 0x0d, 0x3b, 0x97}};
static const wchar_t* kClsidStr = L"{7C3B1E52-4D0A-4B8E-9C61-5A2E8F0D3B97}";

// PINNAME_VIDEO_CAPTURE
static const GUID kPinVideoCapture = {0xFB6C4281, 0x0353, 0x11d1, {0x90, 0x5F, 0x00, 0x00, 0xC0, 0xCC, 0x16, 0xBA}};
// KSCATEGORY_VIDEO_CAMERA, KSCATEGORY_VIDEO, KSCATEGORY_CAPTURE
static const GUID kCatVideoCamera = {0xE5323777, 0xF976, 0x4f5b, {0x9B, 0x55, 0xB9, 0x46, 0x99, 0xC4, 0x6E, 0x44}};
static const GUID kCatVideo = {0x6994AD05, 0x93EF, 0x11D0, {0xA3, 0xCC, 0x00, 0xA0, 0xC9, 0x22, 0x31, 0x96}};
static const GUID kCatCapture = {0x65E8773D, 0x8F56, 0x11D0, {0xA3, 0xB9, 0x00, 0xA0, 0xC9, 0x22, 0x31, 0x96}};

static const UINT32 kW = 464;
static const UINT32 kH = 480;
static const UINT32 kFps = 30;
static const UINT32 kFrameBytes = kW * kH * 3 / 2;  // NV12
static const wchar_t* kPipeName = L"\\\\.\\pipe\\spca533vcam";
static const uint32_t kMagic = 0x56435053;  // "SPCV"

static HINSTANCE g_hInst = nullptr;

// IKsControl (eigene Deklaration, damit ksproxy.h nicht noetig ist)
MIDL_INTERFACE("28F54685-06FD-11D2-B27A-00A0C9223196")
IKsControl : public IUnknown {
 public:
  virtual HRESULT STDMETHODCALLTYPE KsProperty(void* Property, ULONG PropertyLength, void* PropertyData,
                                               ULONG DataLength, ULONG* BytesReturned) = 0;
  virtual HRESULT STDMETHODCALLTYPE KsMethod(void* Method, ULONG MethodLength, void* MethodData, ULONG DataLength,
                                             ULONG* BytesReturned) = 0;
  virtual HRESULT STDMETHODCALLTYPE KsEvent(void* Event, ULONG EventLength, void* EventData, ULONG DataLength,
                                            ULONG* BytesReturned) = 0;
};

// ---------------------------------------------------------------- Logging --

static std::mutex g_logMutex;

static void Log(const char* fmt, ...) {
  char msg[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof msg, fmt, ap);
  va_end(ap);
  std::lock_guard<std::mutex> g(g_logMutex);
  wchar_t base[MAX_PATH];
  DWORD n = GetEnvironmentVariableW(L"ProgramData", base, MAX_PATH);
  std::wstring path = (n > 0 && n < MAX_PATH) ? std::wstring(base) : std::wstring(L"C:\\ProgramData");
  path += L"\\spca533-cam\\log\\vcam.log";
  FILE* f = nullptr;
  if (_wfopen_s(&f, path.c_str(), L"ab") != 0 || !f) return;
  SYSTEMTIME st;
  GetLocalTime(&st);
  fprintf(f, "%02d:%02d:%02d.%03d [pid %lu] %s\r\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
          GetCurrentProcessId(), msg);
  fclose(f);
}

static std::string GuidStr(REFGUID g) {
  wchar_t w[64] = {0};
  StringFromGUID2(g, w, 64);
  char a[64] = {0};
  WideCharToMultiByte(CP_ACP, 0, w, -1, a, 64, nullptr, nullptr);
  return a;
}

// ------------------------------------------------- Bildempfang ueber Pipe --

class Feed {
 public:
  static Feed& I() {
    static Feed* f = new Feed();  // absichtlich nie zerstoert
    return *f;
  }

  void Acquire() {
    std::lock_guard<std::mutex> g(ctl_);
    if (users_++ == 0) StartLocked();
  }
  void Release() {
    std::lock_guard<std::mutex> g(ctl_);
    if (users_ > 0 && --users_ == 0) StopLocked();
  }

  // true, wenn ein echtes Bild vorliegt; sonst Platzhalter
  bool CopyFrame(std::vector<uint8_t>& out) {
    std::lock_guard<std::mutex> g(fm_);
    if (have_) {
      out = frame_;
      return true;
    }
    out = placeholder_;
    return false;
  }

 private:
  Feed() : placeholder_(kFrameBytes, 0x80) {
    memset(placeholder_.data(), 0x28, kW * kH);  // dunkles Grau
  }

  void StartLocked() {
    stop_ = false;
    done_ = false;
    thr_ = std::thread(&Feed::Run, this);
    Log("Feed: gestartet");
  }

  void StopLocked() {
    stop_ = true;
    for (int i = 0; i < 400 && !done_; ++i) {
      CancelSynchronousIo(thr_.native_handle());
      Sleep(5);
    }
    if (thr_.joinable()) thr_.join();
    std::lock_guard<std::mutex> g(fm_);
    have_ = false;
    Log("Feed: gestoppt");
  }

  static bool ReadExact(HANDLE h, void* buf, DWORD n) {
    BYTE* p = static_cast<BYTE*>(buf);
    while (n > 0) {
      DWORD got = 0;
      if (!ReadFile(h, p, n, &got, nullptr) || got == 0) return false;
      p += got;
      n -= got;
    }
    return true;
  }

  void Run() {
    PSECURITY_DESCRIPTOR psd = nullptr;
    SECURITY_ATTRIBUTES sa = {sizeof sa, nullptr, FALSE};
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;;GRGW;;;WD)(A;;GA;;;SY)(A;;GA;;;BA)",
                                                              SDDL_REVISION_1, &psd, nullptr)) {
      sa.lpSecurityDescriptor = psd;
    } else {
      Log("Feed: SDDL fehlgeschlagen (%lu)", GetLastError());
    }
    HANDLE h = INVALID_HANDLE_VALUE;
    while (!stop_ && h == INVALID_HANDLE_VALUE) {
      h = CreateNamedPipeW(kPipeName, PIPE_ACCESS_INBOUND | FILE_FLAG_FIRST_PIPE_INSTANCE,
                           PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 0,
                           1 << 20, 0, &sa);
      if (h == INVALID_HANDLE_VALUE) {
        Log("Feed: CreateNamedPipe Fehler %lu, neuer Versuch", GetLastError());
        Sleep(500);
      }
    }
    while (!stop_ && h != INVALID_HANDLE_VALUE) {
      BOOL ok = ConnectNamedPipe(h, nullptr) ? TRUE : (GetLastError() == ERROR_PIPE_CONNECTED);
      if (!ok) {
        if (stop_) break;
        Sleep(100);
        continue;
      }
      Log("Feed: Client verbunden");
      std::vector<uint8_t> tmp(kFrameBytes);
      while (!stop_) {
        uint32_t hdr[4];
        if (!ReadExact(h, hdr, sizeof hdr)) break;
        if (hdr[0] != kMagic || hdr[1] != kW || hdr[2] != kH || hdr[3] != kFrameBytes) {
          Log("Feed: ungueltiger Header");
          break;
        }
        if (!ReadExact(h, tmp.data(), kFrameBytes)) break;
        std::lock_guard<std::mutex> g(fm_);
        frame_ = tmp;
        have_ = true;
      }
      {
        std::lock_guard<std::mutex> g(fm_);
        have_ = false;
      }
      DisconnectNamedPipe(h);
      Log("Feed: Client getrennt");
    }
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (psd) LocalFree(psd);
    done_ = true;
  }

  std::mutex ctl_;
  std::mutex fm_;
  int users_ = 0;
  std::thread thr_;
  std::atomic<bool> stop_{false};
  std::atomic<bool> done_{false};
  bool have_ = false;
  std::vector<uint8_t> frame_;
  std::vector<uint8_t> placeholder_;
};

// ------------------------------------------------------------- Event-Hilfen --

#define EVENT_GENERATOR_IMPL(QUEUE)                                                                          \
  STDMETHODIMP GetEvent(DWORD dwFlags, IMFMediaEvent** ppEvent) override {                                   \
    if (!(QUEUE)) return MF_E_SHUTDOWN;                                                                      \
    return (QUEUE)->GetEvent(dwFlags, ppEvent);                                                              \
  }                                                                                                          \
  STDMETHODIMP BeginGetEvent(IMFAsyncCallback* pCallback, IUnknown* punkState) override {                    \
    if (!(QUEUE)) return MF_E_SHUTDOWN;                                                                      \
    return (QUEUE)->BeginGetEvent(pCallback, punkState);                                                     \
  }                                                                                                          \
  STDMETHODIMP EndGetEvent(IMFAsyncResult* pResult, IMFMediaEvent** ppEvent) override {                      \
    if (!(QUEUE)) return MF_E_SHUTDOWN;                                                                      \
    return (QUEUE)->EndGetEvent(pResult, ppEvent);                                                           \
  }                                                                                                          \
  STDMETHODIMP QueueEvent(MediaEventType met, REFGUID guidExtendedType, HRESULT hrStatus,                    \
                          const PROPVARIANT* pvValue) override {                                             \
    if (!(QUEUE)) return MF_E_SHUTDOWN;                                                                      \
    return (QUEUE)->QueueEventParamVar(met, guidExtendedType, hrStatus, pvValue);                            \
  }

// ----------------------------------------------------------- Medien-Stream --

class MediaStream final : public IMFMediaStream2 {
 public:
  MediaStream(IMFMediaSource* src, IMFStreamDescriptor* sd) : src_(src), sd_(sd) {}

  HRESULT Init() { return MFCreateEventQueue(&q_); }

  ~MediaStream() { StopWorker(); }

  // IUnknown
  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaEventGenerator) ||
        riid == __uuidof(IMFMediaStream) || riid == __uuidof(IMFMediaStream2)) {
      *ppv = static_cast<IMFMediaStream2*>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
  STDMETHODIMP_(ULONG) Release() override {
    ULONG r = InterlockedDecrement(&ref_);
    if (r == 0) delete this;
    return r;
  }

  // IMFMediaEventGenerator
  EVENT_GENERATOR_IMPL(q_)

  // IMFMediaStream
  STDMETHODIMP GetMediaSource(IMFMediaSource** pp) override {
    if (!pp) return E_POINTER;
    std::lock_guard<std::mutex> g(m_);
    if (shutdown_ || !src_) return MF_E_SHUTDOWN;
    *pp = src_.Get();
    (*pp)->AddRef();
    return S_OK;
  }
  STDMETHODIMP GetStreamDescriptor(IMFStreamDescriptor** pp) override {
    if (!pp) return E_POINTER;
    std::lock_guard<std::mutex> g(m_);
    if (shutdown_) return MF_E_SHUTDOWN;
    *pp = sd_.Get();
    (*pp)->AddRef();
    return S_OK;
  }
  STDMETHODIMP RequestSample(IUnknown* pToken) override {
    std::lock_guard<std::mutex> g(m_);
    if (shutdown_) return MF_E_SHUTDOWN;
    if (pToken) pToken->AddRef();
    tokens_.push_back(pToken);
    cv_.notify_all();
    return S_OK;
  }

  // IMFMediaStream2
  STDMETHODIMP SetStreamState(MF_STREAM_STATE value) override {
    std::lock_guard<std::mutex> g(m_);
    state_ = value;
    return S_OK;
  }
  STDMETHODIMP GetStreamState(MF_STREAM_STATE* value) override {
    if (!value) return E_POINTER;
    std::lock_guard<std::mutex> g(m_);
    *value = state_;
    return S_OK;
  }

  // Steuerung durch die Quelle
  HRESULT Start() {
    {
      std::lock_guard<std::mutex> g(m_);
      if (shutdown_) return MF_E_SHUTDOWN;
      state_ = MF_STREAM_STATE_RUNNING;
      stop_ = false;
      if (!thr_.joinable()) thr_ = std::thread(&MediaStream::Worker, this);
    }
    return q_->QueueEventParamVar(MEStreamStarted, GUID_NULL, S_OK, nullptr);
  }
  HRESULT Stop() {
    StopWorker();
    {
      std::lock_guard<std::mutex> g(m_);
      state_ = MF_STREAM_STATE_STOPPED;
    }
    return q_ ? q_->QueueEventParamVar(MEStreamStopped, GUID_NULL, S_OK, nullptr) : S_OK;
  }
  void Shutdown() {
    StopWorker();
    {
      std::lock_guard<std::mutex> g(m_);
      shutdown_ = true;
      src_.Reset();
    }
    if (q_) q_->Shutdown();
  }

 private:
  void StopWorker() {
    std::thread t;
    std::deque<IUnknown*> left;
    {
      std::lock_guard<std::mutex> g(m_);
      stop_ = true;
      cv_.notify_all();
      t = std::move(thr_);
    }
    if (t.joinable()) t.join();
    {
      std::lock_guard<std::mutex> g(m_);
      left.swap(tokens_);
    }
    for (IUnknown* u : left)
      if (u) u->Release();
  }

  void Worker() {
    timeBeginPeriod(1);
    using clk = std::chrono::steady_clock;
    auto next = clk::now();
    Log("Stream: Worker gestartet");
    for (;;) {
      ComPtr<IUnknown> token;
      {
        std::unique_lock<std::mutex> lk(m_);
        cv_.wait(lk, [&] { return stop_ || !tokens_.empty(); });
        if (stop_) break;
        token.Attach(tokens_.front());
        tokens_.pop_front();
      }
      auto now = clk::now();
      if (next > now)
        std::this_thread::sleep_until(next);
      else
        next = now;
      next += std::chrono::microseconds(1000000 / kFps);
      Deliver(token.Get());
    }
    Log("Stream: Worker beendet");
    timeEndPeriod(1);
  }

  void Deliver(IUnknown* token) {
    std::vector<uint8_t>& buf = scratch_;
    Feed::I().CopyFrame(buf);
    if (buf.size() != kFrameBytes) buf.assign(kFrameBytes, 0x80);

    ComPtr<IMFMediaBuffer> mb;
    if (FAILED(MFCreateMemoryBuffer(kFrameBytes, &mb))) return;
    BYTE* p = nullptr;
    if (FAILED(mb->Lock(&p, nullptr, nullptr))) return;
    memcpy(p, buf.data(), kFrameBytes);
    mb->Unlock();
    mb->SetCurrentLength(kFrameBytes);

    ComPtr<IMFSample> s;
    if (FAILED(MFCreateSample(&s))) return;
    s->AddBuffer(mb.Get());
    s->SetSampleTime(MFGetSystemTime());
    s->SetSampleDuration(10000000 / kFps);
    s->SetUINT32(MFSampleExtension_CleanPoint, TRUE);
    if (token) s->SetUnknown(MFSampleExtension_Token, token);
    HRESULT hr = q_->QueueEventParamUnk(MEMediaSample, GUID_NULL, S_OK, s.Get());
    if (FAILED(hr)) Log("Stream: QueueEvent(MEMediaSample) Fehler 0x%08lX", hr);
  }

  LONG ref_ = 1;
  std::mutex m_;
  std::condition_variable cv_;
  std::deque<IUnknown*> tokens_;
  std::thread thr_;
  bool stop_ = false;
  bool shutdown_ = false;
  MF_STREAM_STATE state_ = MF_STREAM_STATE_STOPPED;
  ComPtr<IMFMediaSource> src_;
  ComPtr<IMFStreamDescriptor> sd_;
  ComPtr<IMFMediaEventQueue> q_;
  std::vector<uint8_t> scratch_;
};

// ------------------------------------------------------------ Medien-Quelle --

class MediaSource final : public IMFMediaSourceEx, public IMFGetService, public IKsControl {
 public:
  MediaSource() { Log("Quelle: erzeugt"); }

  ~MediaSource() {
    if (feedHeld_) Feed::I().Release();
    Log("Quelle: zerstoert");
  }

  HRESULT Init() {
    HRESULT hr = MFCreateEventQueue(&q_);
    if (FAILED(hr)) return hr;
    hr = MFCreateAttributes(&attrs_, 2);
    if (FAILED(hr)) return hr;

    ComPtr<IMFMediaType> mt;
    hr = MFCreateMediaType(&mt);
    if (FAILED(hr)) return hr;
    mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    MFSetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, kW, kH);
    MFSetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE, kFps, 1);
    MFSetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE_RANGE_MIN, kFps, 1);
    MFSetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE_RANGE_MAX, kFps, 1);
    MFSetAttributeRatio(mt.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    mt->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
    mt->SetUINT32(MF_MT_DEFAULT_STRIDE, kW);
    mt->SetUINT32(MF_MT_SAMPLE_SIZE, kFrameBytes);
    mt->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);

    IMFMediaType* types[1] = {mt.Get()};
    hr = MFCreateStreamDescriptor(0, 1, types, &sd_);
    if (FAILED(hr)) return hr;
    ComPtr<IMFMediaTypeHandler> th;
    hr = sd_->GetMediaTypeHandler(&th);
    if (FAILED(hr)) return hr;
    hr = th->SetCurrentMediaType(mt.Get());
    if (FAILED(hr)) return hr;

    sd_->SetUINT32(MF_DEVICESTREAM_STREAM_ID, 0);
    sd_->SetGUID(MF_DEVICESTREAM_STREAM_CATEGORY, kPinVideoCapture);
    sd_->SetUINT32(MF_DEVICESTREAM_FRAMESERVER_SHARED, 1);
    sd_->SetUINT32(MF_DEVICESTREAM_ATTRIBUTE_FRAMESOURCE_TYPES, (UINT32)MFFrameSourceTypes_Color);

    hr = MFCreatePresentationDescriptor(1, sd_.GetAddressOf(), &pd_);
    if (FAILED(hr)) return hr;
    pd_->SelectStream(0);

    stream_.Attach(new (std::nothrow) MediaStream(static_cast<IMFMediaSource*>(this), sd_.Get()));
    if (!stream_) return E_OUTOFMEMORY;
    hr = stream_->Init();
    if (FAILED(hr)) return hr;

    Feed::I().Acquire();
    feedHeld_ = true;
    Log("Quelle: Init ok");
    return S_OK;
  }

  // IUnknown
  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaEventGenerator) ||
        riid == __uuidof(IMFMediaSource) || riid == __uuidof(IMFMediaSourceEx)) {
      *ppv = static_cast<IMFMediaSourceEx*>(this);
    } else if (riid == __uuidof(IMFGetService)) {
      *ppv = static_cast<IMFGetService*>(this);
    } else if (riid == __uuidof(IKsControl)) {
      *ppv = static_cast<IKsControl*>(this);
    } else {
      *ppv = nullptr;
      Log("Quelle: QI nicht unterstuetzt: %s", GuidStr(riid).c_str());
      return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
  STDMETHODIMP_(ULONG) Release() override {
    ULONG r = InterlockedDecrement(&ref_);
    if (r == 0) delete this;
    return r;
  }

  // IMFMediaEventGenerator
  EVENT_GENERATOR_IMPL(q_)

  // IMFMediaSource
  STDMETHODIMP GetCharacteristics(DWORD* pdwCharacteristics) override {
    if (!pdwCharacteristics) return E_POINTER;
    *pdwCharacteristics = MFMEDIASOURCE_IS_LIVE;
    return S_OK;
  }
  STDMETHODIMP CreatePresentationDescriptor(IMFPresentationDescriptor** ppPD) override {
    if (!ppPD) return E_POINTER;
    std::lock_guard<std::mutex> g(m_);
    if (shutdown_) return MF_E_SHUTDOWN;
    return pd_->Clone(ppPD);
  }
  STDMETHODIMP Start(IMFPresentationDescriptor* pPD, const GUID* pguidTimeFormat,
                     const PROPVARIANT* pvarStartPosition) override {
    Log("Quelle: Start");
    if (!pPD) return E_POINTER;
    if (pguidTimeFormat && *pguidTimeFormat != GUID_NULL) return MF_E_UNSUPPORTED_TIME_FORMAT;
    std::lock_guard<std::mutex> g(m_);
    if (shutdown_) return MF_E_SHUTDOWN;
    (void)pvarStartPosition;
    IUnknown* st = static_cast<IMFMediaStream*>(stream_.Get());
    HRESULT hr = q_->QueueEventParamUnk(started_ ? MEUpdatedStream : MENewStream, GUID_NULL, S_OK, st);
    if (FAILED(hr)) return hr;
    started_ = true;
    hr = stream_->Start();
    if (FAILED(hr)) return hr;
    PROPVARIANT var;
    PropVariantInit(&var);
    return q_->QueueEventParamVar(MESourceStarted, GUID_NULL, S_OK, &var);
  }
  STDMETHODIMP Stop() override {
    Log("Quelle: Stop");
    std::lock_guard<std::mutex> g(m_);
    if (shutdown_) return MF_E_SHUTDOWN;
    stream_->Stop();
    return q_->QueueEventParamVar(MESourceStopped, GUID_NULL, S_OK, nullptr);
  }
  STDMETHODIMP Pause() override { return MF_E_INVALID_STATE_TRANSITION; }
  STDMETHODIMP Shutdown() override {
    Log("Quelle: Shutdown");
    {
      std::lock_guard<std::mutex> g(m_);
      if (shutdown_) return S_OK;
      shutdown_ = true;
    }
    if (stream_) stream_->Shutdown();
    if (q_) q_->Shutdown();
    if (feedHeld_) {
      Feed::I().Release();
      feedHeld_ = false;
    }
    return S_OK;
  }

  // IMFMediaSourceEx
  STDMETHODIMP GetSourceAttributes(IMFAttributes** pp) override {
    if (!pp) return E_POINTER;
    return attrs_.CopyTo(pp);
  }
  STDMETHODIMP GetStreamAttributes(DWORD dwStreamIdentifier, IMFAttributes** pp) override {
    if (!pp) return E_POINTER;
    if (dwStreamIdentifier != 0) return MF_E_INVALIDSTREAMNUMBER;
    return sd_.CopyTo(pp);  // IMFStreamDescriptor ist ein IMFAttributes
  }
  STDMETHODIMP SetD3DManager(IUnknown*) override { return S_OK; }

  // IMFGetService
  STDMETHODIMP GetService(REFGUID, REFIID, LPVOID* ppv) override {
    if (ppv) *ppv = nullptr;
    return MF_E_UNSUPPORTED_SERVICE;
  }

  // IKsControl: keine Kamera-Eigenschaften
  STDMETHODIMP KsProperty(void*, ULONG, void*, ULONG, ULONG* br) override {
    if (br) *br = 0;
    return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
  }
  STDMETHODIMP KsMethod(void*, ULONG, void*, ULONG, ULONG* br) override {
    if (br) *br = 0;
    return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
  }
  STDMETHODIMP KsEvent(void*, ULONG, void*, ULONG, ULONG* br) override {
    if (br) *br = 0;
    return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
  }

 private:
  LONG ref_ = 1;
  std::mutex m_;
  bool shutdown_ = false;
  bool started_ = false;
  bool feedHeld_ = false;
  ComPtr<IMFMediaEventQueue> q_;
  ComPtr<IMFAttributes> attrs_;
  ComPtr<IMFStreamDescriptor> sd_;
  ComPtr<IMFPresentationDescriptor> pd_;
  ComPtr<MediaStream> stream_;
};

// -------------------------------------------------------------- Activator --
// Windows erzeugt die Quelle ueber IMFActivate (ActivateObject liefert die Quelle).

class Activator final : public IMFActivate {
 public:
  Activator() { MFCreateAttributes(&a_, 0); }
  HRESULT Ok() const { return a_ ? S_OK : E_OUTOFMEMORY; }

  // IUnknown
  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFAttributes) || riid == __uuidof(IMFActivate)) {
      *ppv = static_cast<IMFActivate*>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    Log("Activator: QI nicht unterstuetzt: %s", GuidStr(riid).c_str());
    return E_NOINTERFACE;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
  STDMETHODIMP_(ULONG) Release() override {
    ULONG r = InterlockedDecrement(&ref_);
    if (r == 0) delete this;
    return r;
  }

  // IMFActivate
  STDMETHODIMP ActivateObject(REFIID riid, void** ppv) override {
    Log("Activator: ActivateObject fuer %s", GuidStr(riid).c_str());
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    MediaSource* s = new (std::nothrow) MediaSource();
    if (!s) return E_OUTOFMEMORY;
    HRESULT hr = s->Init();
    if (SUCCEEDED(hr)) hr = s->QueryInterface(riid, ppv);
    if (SUCCEEDED(hr)) s->QueryInterface(IID_PPV_ARGS(&src_));
    s->Release();
    Log("Activator: ActivateObject -> 0x%08lX", hr);
    return hr;
  }
  STDMETHODIMP ShutdownObject() override {
    if (src_) {
      src_->Shutdown();
      src_.Reset();
    }
    return S_OK;
  }
  STDMETHODIMP DetachObject() override {
    src_.Reset();
    return S_OK;
  }

  // IMFAttributes: an einen internen Attributspeicher weiterleiten
  STDMETHODIMP GetItem(REFGUID k, PROPVARIANT* v) override { return a_->GetItem(k, v); }
  STDMETHODIMP GetItemType(REFGUID k, MF_ATTRIBUTE_TYPE* t) override { return a_->GetItemType(k, t); }
  STDMETHODIMP CompareItem(REFGUID k, REFPROPVARIANT v, BOOL* r) override { return a_->CompareItem(k, v, r); }
  STDMETHODIMP Compare(IMFAttributes* o, MF_ATTRIBUTES_MATCH_TYPE t, BOOL* r) override {
    return a_->Compare(o, t, r);
  }
  STDMETHODIMP GetUINT32(REFGUID k, UINT32* v) override { return a_->GetUINT32(k, v); }
  STDMETHODIMP GetUINT64(REFGUID k, UINT64* v) override { return a_->GetUINT64(k, v); }
  STDMETHODIMP GetDouble(REFGUID k, double* v) override { return a_->GetDouble(k, v); }
  STDMETHODIMP GetGUID(REFGUID k, GUID* v) override { return a_->GetGUID(k, v); }
  STDMETHODIMP GetStringLength(REFGUID k, UINT32* n) override { return a_->GetStringLength(k, n); }
  STDMETHODIMP GetString(REFGUID k, LPWSTR b, UINT32 sz, UINT32* n) override {
    return a_->GetString(k, b, sz, n);
  }
  STDMETHODIMP GetAllocatedString(REFGUID k, LPWSTR* p, UINT32* n) override {
    return a_->GetAllocatedString(k, p, n);
  }
  STDMETHODIMP GetBlobSize(REFGUID k, UINT32* n) override { return a_->GetBlobSize(k, n); }
  STDMETHODIMP GetBlob(REFGUID k, UINT8* b, UINT32 sz, UINT32* n) override { return a_->GetBlob(k, b, sz, n); }
  STDMETHODIMP GetAllocatedBlob(REFGUID k, UINT8** b, UINT32* n) override {
    return a_->GetAllocatedBlob(k, b, n);
  }
  STDMETHODIMP GetUnknown(REFGUID k, REFIID r, LPVOID* p) override { return a_->GetUnknown(k, r, p); }
  STDMETHODIMP SetItem(REFGUID k, REFPROPVARIANT v) override { return a_->SetItem(k, v); }
  STDMETHODIMP DeleteItem(REFGUID k) override { return a_->DeleteItem(k); }
  STDMETHODIMP DeleteAllItems() override { return a_->DeleteAllItems(); }
  STDMETHODIMP SetUINT32(REFGUID k, UINT32 v) override { return a_->SetUINT32(k, v); }
  STDMETHODIMP SetUINT64(REFGUID k, UINT64 v) override { return a_->SetUINT64(k, v); }
  STDMETHODIMP SetDouble(REFGUID k, double v) override { return a_->SetDouble(k, v); }
  STDMETHODIMP SetGUID(REFGUID k, REFGUID v) override { return a_->SetGUID(k, v); }
  STDMETHODIMP SetString(REFGUID k, LPCWSTR v) override { return a_->SetString(k, v); }
  STDMETHODIMP SetBlob(REFGUID k, const UINT8* b, UINT32 sz) override { return a_->SetBlob(k, b, sz); }
  STDMETHODIMP SetUnknown(REFGUID k, IUnknown* u) override { return a_->SetUnknown(k, u); }
  STDMETHODIMP LockStore() override { return a_->LockStore(); }
  STDMETHODIMP UnlockStore() override { return a_->UnlockStore(); }
  STDMETHODIMP GetCount(UINT32* n) override { return a_->GetCount(n); }
  STDMETHODIMP GetItemByIndex(UINT32 i, GUID* k, PROPVARIANT* v) override { return a_->GetItemByIndex(i, k, v); }
  STDMETHODIMP CopyAllItems(IMFAttributes* d) override { return a_->CopyAllItems(d); }

 private:
  LONG ref_ = 1;
  ComPtr<IMFAttributes> a_;
  ComPtr<IMFMediaSource> src_;
};

// ------------------------------------------------------------- Class Factory --

class Factory final : public IClassFactory {
 public:
  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IClassFactory)) {
      *ppv = static_cast<IClassFactory*>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
  STDMETHODIMP_(ULONG) Release() override {
    ULONG r = InterlockedDecrement(&ref_);
    if (r == 0) delete this;
    return r;
  }
  STDMETHODIMP CreateInstance(IUnknown* outer, REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (outer) return CLASS_E_NOAGGREGATION;
    Log("Factory: CreateInstance angefragt fuer %s", GuidStr(riid).c_str());
    if (riid == __uuidof(IMFActivate)) {
      Activator* act = new (std::nothrow) Activator();
      if (!act) return E_OUTOFMEMORY;
      HRESULT ah = act->Ok();
      if (SUCCEEDED(ah)) ah = act->QueryInterface(riid, ppv);
      act->Release();
      Log("Factory: Activator -> 0x%08lX", ah);
      return ah;
    }
    MediaSource* s = new (std::nothrow) MediaSource();
    if (!s) return E_OUTOFMEMORY;
    HRESULT hr = s->Init();
    if (SUCCEEDED(hr)) hr = s->QueryInterface(riid, ppv);
    s->Release();
    Log("Factory: CreateInstance -> 0x%08lX", hr);
    return hr;
  }
  STDMETHODIMP LockServer(BOOL) override { return S_OK; }

 private:
  LONG ref_ = 1;
};

// ------------------------------------------------------------- DLL-Exporte --

BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    g_hInst = h;
    DisableThreadLibraryCalls(h);
  }
  return TRUE;
}

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
  if (!ppv) return E_POINTER;
  *ppv = nullptr;
  if (rclsid != CLSID_Spca533VCam) return CLASS_E_CLASSNOTAVAILABLE;
  Factory* f = new (std::nothrow) Factory();
  if (!f) return E_OUTOFMEMORY;
  HRESULT hr = f->QueryInterface(riid, ppv);
  f->Release();
  return hr;
}

STDAPI DllCanUnloadNow() { return S_FALSE; }

static std::wstring ClsidKey() { return std::wstring(L"Software\\Classes\\CLSID\\") + kClsidStr; }

STDAPI DllRegisterServer() {
  wchar_t path[MAX_PATH];
  if (!GetModuleFileNameW(g_hInst, path, MAX_PATH)) return HRESULT_FROM_WIN32(GetLastError());
  HKEY k = nullptr;
  LONG r = RegCreateKeyExW(HKEY_LOCAL_MACHINE, (ClsidKey() + L"\\InprocServer32").c_str(), 0, nullptr, 0,
                           KEY_WRITE | KEY_WOW64_64KEY, nullptr, &k, nullptr);
  if (r != ERROR_SUCCESS) return HRESULT_FROM_WIN32(r);
  RegSetValueExW(k, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE*>(path),
                 static_cast<DWORD>((wcslen(path) + 1) * sizeof(wchar_t)));
  static const wchar_t kBoth[] = L"Both";
  RegSetValueExW(k, L"ThreadingModel", 0, REG_SZ, reinterpret_cast<const BYTE*>(kBoth), sizeof(kBoth));
  RegCloseKey(k);
  return S_OK;
}

STDAPI DllUnregisterServer() {
  LONG r = RegDeleteTreeW(HKEY_LOCAL_MACHINE, ClsidKey().c_str());
  if (r != ERROR_SUCCESS && r != ERROR_FILE_NOT_FOUND) return HRESULT_FROM_WIN32(r);
  return S_OK;
}

static bool IsRegistered() {
  HKEY k = nullptr;
  LONG r = RegOpenKeyExW(HKEY_LOCAL_MACHINE, (ClsidKey() + L"\\InprocServer32").c_str(), 0,
                         KEY_READ | KEY_WOW64_64KEY, &k);
  if (r == ERROR_SUCCESS) RegCloseKey(k);
  return r == ERROR_SUCCESS;
}

// ------------------------------------------ Hilfsfunktionen fuer die .exe --

static IMFVirtualCamera* g_vcam = nullptr;

// Meldet die Kamera fuer die Dauer des Aufrufers an (Session-Lebensdauer).
STDAPI SpcaVCamStart() {
  if (!IsRegistered()) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
  if (g_vcam) return S_OK;
  HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  (void)hr;  // S_FALSE / RPC_E_CHANGED_MODE sind hier unkritisch
  hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
  if (FAILED(hr)) {
    Log("MFStartup 0x%08lX", hr);
    return hr;
  }
  GUID cats[3] = {kCatVideoCamera, kCatVideo, kCatCapture};
  hr = MFCreateVirtualCamera(MFVirtualCameraType_SoftwareCameraSource, MFVirtualCameraLifetime_Session,
                             MFVirtualCameraAccess_CurrentUser, L"SPCA533 Kamera", kClsidStr, cats, 3, &g_vcam);
  if (FAILED(hr)) {
    Log("MFCreateVirtualCamera 0x%08lX", hr);
    return hr;
  }
  hr = g_vcam->Start(nullptr);
  Log("IMFVirtualCamera::Start -> 0x%08lX", hr);
  return hr;
}

STDAPI SpcaVCamStop() {
  if (g_vcam) {
    g_vcam->Remove();
    g_vcam->Shutdown();
    g_vcam->Release();
    g_vcam = nullptr;
  }
  MFShutdown();
  return S_OK;
}
