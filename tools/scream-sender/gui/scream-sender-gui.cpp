// Scream Sender — оконное приложение для Windows 10/11.
// Захватывает звук устройства вывода через WASAPI loopback (драйвер не нужен)
// и шлёт его протоколом Scream на DigiFox (или любой приёмник Scream).
//
// Сборка (MinGW-w64):
//   x86_64-w64-mingw32-windres app.rc -O coff -o app.res
//   x86_64-w64-mingw32-g++ -O2 -s -static -municode -mwindows -o ScreamSender.exe
//     scream-sender-gui.cpp app.res -lole32 -lws2_32 -lavrt -lshell32 -lwinmm -lcomctl32 -luuid
//
// Лицензия: MIT.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <shellapi.h>
#include <timeapi.h>
#include <mmreg.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <propsys.h>

#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

#include "resource.h"

// ---------------------------------------------------------------- GUID-ы
static const GUID kCLSID_MMDeviceEnumerator = {0xBCDE0395, 0xE52F, 0x467C, {0x8E,0x3D,0xC4,0x57,0x92,0x91,0x69,0x2E}};
static const GUID kIID_IMMDeviceEnumerator  = {0xA95664D2, 0x9614, 0x4F35, {0xA7,0x46,0xDE,0x8D,0xB6,0x36,0x17,0xE6}};
static const GUID kIID_IAudioClient         = {0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1,0x78,0xC2,0xF5,0x68,0xA7,0x03,0xB2}};
static const GUID kIID_IAudioCaptureClient  = {0xC8ADBD64, 0xE71E, 0x48A0, {0xA4,0xDE,0x18,0x5C,0x39,0x5C,0xD3,0x17}};
static const GUID kIID_IAudioRenderClient   = {0xF294ACFC, 0x3146, 0x4483, {0xA7,0xBF,0xAD,0xDC,0xA7,0xC2,0x60,0xE2}};
static const GUID kSUBTYPE_PCM              = {0x00000001, 0x0000, 0x0010, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71}};
static const GUID kSUBTYPE_IEEE_FLOAT       = {0x00000003, 0x0000, 0x0010, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71}};
static const PROPERTYKEY kPKEY_FriendlyName = {{0xA45C254E, 0xDF1C, 0x4EFD, {0x80,0x20,0x67,0xD1,0x46,0xA8,0x50,0xE0}}, 14};

#ifndef AUDCLNT_E_DEVICE_INVALIDATED
#define AUDCLNT_E_DEVICE_INVALIDATED ((HRESULT)0x88890004L)
#endif

static const size_t kPayload = 1152;
static const wchar_t* kAppName = L"Scream Sender";
static const wchar_t* kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t* kRunValue = L"ScreamSender";

// ---------------------------------------------------------------- настройки
struct Settings {
    std::wstring ip;              // адрес Фокса; пусто — multicast 239.255.77.77
    std::wstring deviceId;        // пусто — устройство Windows по умолчанию
    int port = 4010;
    int bits = 32;
    bool sendOnStart = false;     // при запуске сразу начинать отправку
};
static Settings g_set;

// ---------------------------------------------------------------- общее состояние
static CRITICAL_SECTION g_cs;
static std::wstring g_status = L"Остановлено";
static volatile LONG g_stop = 1;
static HANDLE g_worker = nullptr;
static HWND g_wnd = nullptr;
static double g_peak = 0;             // пиковый уровень за интервал, 0..1
static uint64_t g_packets = 0;

// сеть/формат, видимые потоку отправки (копируются при старте)
struct RunParams { std::wstring ip, deviceId; int port, bits; };
static RunParams g_run;

static void setStatus(const std::wstring& s) {
    EnterCriticalSection(&g_cs); g_status = s; LeaveCriticalSection(&g_cs);
}
static std::wstring fmt(const wchar_t* f, ...) {
    wchar_t buf[512];
    va_list ap; va_start(ap, f); _vsnwprintf(buf, 511, f, ap); va_end(ap);
    buf[511] = 0; return buf;
}
static std::string toUtf8(const std::wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, nullptr, nullptr);
    return s;
}
static std::wstring fromUtf8(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
    return w;
}
template <class T> static void safeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

// ---------------------------------------------------------------- ini рядом с exe
static std::wstring exePath() {
    wchar_t buf[MAX_PATH]; DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::wstring(buf, n);
}
static std::wstring iniPath() {
    std::wstring p = exePath();
    size_t slash = p.find_last_of(L"\\/");
    return (slash == std::wstring::npos ? L"" : p.substr(0, slash + 1)) + L"scream-sender.ini";
}
static void loadSettings() {
    FILE* f = _wfopen(iniPath().c_str(), L"rb");
    if (!f) return;
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        std::string l(line);
        while (!l.empty() && (l.back() == '\n' || l.back() == '\r' || l.back() == ' ')) l.pop_back();
        size_t eq = l.find('=');
        if (eq == std::string::npos) continue;
        std::string k = l.substr(0, eq), v = l.substr(eq + 1);
        if (k == "ip") g_set.ip = fromUtf8(v);
        else if (k == "port") g_set.port = atoi(v.c_str());
        else if (k == "bits") g_set.bits = atoi(v.c_str());
        else if (k == "device_id") g_set.deviceId = fromUtf8(v);
        else if (k == "send_on_start") g_set.sendOnStart = v == "1";
    }
    fclose(f);
    if (g_set.bits != 16 && g_set.bits != 24 && g_set.bits != 32) g_set.bits = 32;
    if (g_set.port <= 0 || g_set.port > 65535) g_set.port = 4010;
}
static void saveSettings() {
    FILE* f = _wfopen(iniPath().c_str(), L"wb");
    if (!f) return;
    fprintf(f, "ip=%s\r\nport=%d\r\nbits=%d\r\ndevice_id=%s\r\nsend_on_start=%d\r\n",
            toUtf8(g_set.ip).c_str(), g_set.port, g_set.bits, toUtf8(g_set.deviceId).c_str(),
            g_set.sendOnStart ? 1 : 0);
    fclose(f);
}

// ---------------------------------------------------------------- автозапуск
static bool autostartEnabled() {
    HKEY k; if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_READ, &k) != ERROR_SUCCESS) return false;
    bool ok = RegQueryValueExW(k, kRunValue, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
    RegCloseKey(k); return ok;
}
static void setAutostart(bool on) {
    HKEY k; if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &k) != ERROR_SUCCESS) return;
    if (on) {
        std::wstring cmd = L"\"" + exePath() + L"\" --tray";
        RegSetValueExW(k, kRunValue, 0, REG_SZ, (const BYTE*)cmd.c_str(), (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(k, kRunValue);
    }
    RegCloseKey(k);
}

// ---------------------------------------------------------------- устройства
static std::wstring deviceName(IMMDevice* dev) {
    std::wstring name = L"(без имени)";
    IPropertyStore* ps = nullptr;
    if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &ps))) {
        PROPVARIANT v; PropVariantInit(&v);
        if (SUCCEEDED(ps->GetValue(kPKEY_FriendlyName, &v)) && v.vt == VT_LPWSTR && v.pwszVal) name = v.pwszVal;
        PropVariantClear(&v); ps->Release();
    }
    return name;
}
static std::wstring deviceId(IMMDevice* dev) {
    std::wstring id; LPWSTR p = nullptr;
    if (SUCCEEDED(dev->GetId(&p)) && p) { id = p; CoTaskMemFree(p); }
    return id;
}
struct DevInfo { std::wstring id, name; };
static std::vector<DevInfo> listDevices() {
    std::vector<DevInfo> out;
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(kCLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL, kIID_IMMDeviceEnumerator, (void**)&en))) return out;
    IMMDeviceCollection* col = nullptr;
    if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col))) {
        UINT n = 0; col->GetCount(&n);
        for (UINT i = 0; i < n; ++i) {
            IMMDevice* d = nullptr;
            if (SUCCEEDED(col->Item(i, &d))) { out.push_back({deviceId(d), deviceName(d)}); d->Release(); }
        }
        col->Release();
    }
    en->Release();
    return out;
}

// ---------------------------------------------------------------- формат
enum class SampleKind { Float32, Int16, Int24, Int32, Unknown };
struct Format { SampleKind kind = SampleKind::Unknown; UINT32 rate = 0; UINT16 channels = 0, blockAlign = 0; DWORD mask = 0; };

static Format parseFormat(const WAVEFORMATEX* w) {
    Format f; f.rate = w->nSamplesPerSec; f.channels = w->nChannels; f.blockAlign = w->nBlockAlign;
    bool isFloat = false, isPcm = false;
    if (w->wFormatTag == WAVE_FORMAT_EXTENSIBLE && w->cbSize >= 22) {
        const WAVEFORMATEXTENSIBLE* e = (const WAVEFORMATEXTENSIBLE*)w;
        isFloat = IsEqualGUID(e->SubFormat, kSUBTYPE_IEEE_FLOAT);
        isPcm = IsEqualGUID(e->SubFormat, kSUBTYPE_PCM);
        f.mask = e->dwChannelMask;
    } else {
        isFloat = w->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
        isPcm = w->wFormatTag == WAVE_FORMAT_PCM;
    }
    if (isFloat && w->wBitsPerSample == 32) f.kind = SampleKind::Float32;
    else if (isPcm && w->wBitsPerSample == 16) f.kind = SampleKind::Int16;
    else if (isPcm && w->wBitsPerSample == 24) f.kind = SampleKind::Int24;
    else if (isPcm && w->wBitsPerSample == 32) f.kind = SampleKind::Int32;
    if (f.mask == 0) {
        switch (f.channels) {
            case 1: f.mask = 0x4; break;  case 2: f.mask = 0x3; break;
            case 4: f.mask = 0x33; break; case 6: f.mask = 0x3F; break;
            case 8: f.mask = 0x63F; break; default: f.mask = (1u << f.channels) - 1;
        }
    }
    return f;
}
static int screamRateByte(UINT32 rate) {
    if (rate % 44100 == 0 && rate / 44100 >= 1 && rate / 44100 <= 127) return 0x80 | (rate / 44100);
    if (rate % 48000 == 0 && rate / 48000 >= 1 && rate / 48000 <= 127) return (int)(rate / 48000);
    return -1;
}
static inline int32_t sampleToI32(const BYTE* p, SampleKind k) {
    switch (k) {
        case SampleKind::Float32: {
            float f; memcpy(&f, p, 4);
            double v = (double)f * 2147483648.0;
            if (!(v == v)) return 0;
            v += (v < 0) ? -0.5 : 0.5;
            if (v >= 2147483647.0) return INT32_MAX;
            if (v <= -2147483648.0) return INT32_MIN;
            return (int32_t)v;
        }
        case SampleKind::Int16: { int16_t s; memcpy(&s, p, 2); return (int32_t)((uint32_t)(uint16_t)s << 16); }
        case SampleKind::Int24: return (int32_t)(((uint32_t)p[0] << 8) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 24));
        case SampleKind::Int32: { int32_t s; memcpy(&s, p, 4); return s; }
        default: return 0;
    }
}
static void appendSample(std::vector<BYTE>& out, int32_t s, int bits) {
    uint32_t u = (uint32_t)s;
    if (bits == 16) { out.push_back((BYTE)(u >> 16)); out.push_back((BYTE)(u >> 24)); }
    else if (bits == 24) { out.push_back((BYTE)(u >> 8)); out.push_back((BYTE)(u >> 16)); out.push_back((BYTE)(u >> 24)); }
    else { out.push_back((BYTE)u); out.push_back((BYTE)(u >> 8)); out.push_back((BYTE)(u >> 16)); out.push_back((BYTE)(u >> 24)); }
}

// ---------------------------------------------------------------- сеть
struct Sender {
    SOCKET s = INVALID_SOCKET;
    sockaddr_in dst{};
    BYTE header[5]{};
    std::vector<BYTE> pending;
    std::wstring target;

    bool open(const std::wstring& ipIn, int port, std::wstring& err) {
        std::string ip = toUtf8(ipIn.empty() ? L"239.255.77.77" : ipIn);
        s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET) { err = L"Не удалось открыть сокет"; return false; }
        dst.sin_family = AF_INET; dst.sin_port = htons((u_short)port);
        if (inet_pton(AF_INET, ip.c_str(), &dst.sin_addr) != 1) {
            addrinfo hints{}, *res = nullptr;
            hints.ai_family = AF_INET; hints.ai_socktype = SOCK_DGRAM;
            if (getaddrinfo(ip.c_str(), nullptr, &hints, &res) != 0 || !res) { err = L"Адрес не найден: " + fromUtf8(ip); return false; }
            dst.sin_addr = ((sockaddr_in*)res->ai_addr)->sin_addr;
            freeaddrinfo(res);
        }
        uint8_t first = (uint8_t)(ntohl(dst.sin_addr.s_addr) >> 24);
        if (first >= 224 && first <= 239) { DWORD ttl = 1; setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL, (const char*)&ttl, sizeof ttl); }
        char buf[INET_ADDRSTRLEN]; inet_ntop(AF_INET, &dst.sin_addr, buf, sizeof buf);
        target = fromUtf8(buf) + L":" + std::to_wstring(port);
        return true;
    }
    void close() { if (s != INVALID_SOCKET) { closesocket(s); s = INVALID_SOCKET; } }
    void setFormat(int rb, int bits, int ch, DWORD mask) {
        header[0] = (BYTE)rb; header[1] = (BYTE)bits; header[2] = (BYTE)ch;
        header[3] = (BYTE)(mask & 0xFF); header[4] = (BYTE)((mask >> 8) & 0xFF);
        pending.clear();
    }
    void flushFull() {
        BYTE pkt[5 + kPayload]; memcpy(pkt, header, 5);
        size_t off = 0;
        while (pending.size() - off >= kPayload) {
            memcpy(pkt + 5, pending.data() + off, kPayload);
            sendto(s, (const char*)pkt, (int)sizeof pkt, 0, (sockaddr*)&dst, sizeof dst);
            off += kPayload;
            InterlockedIncrement64((LONG64*)&g_packets);
        }
        if (off) pending.erase(pending.begin(), pending.begin() + off);
    }
};

// ---------------------------------------------------------------- поток отправки
static IMMDevice* findDevice(IMMDeviceEnumerator* en, const std::wstring& id) {
    IMMDevice* d = nullptr;
    if (id.empty()) en->GetDefaultAudioEndpoint(eRender, eConsole, &d);
    else en->GetDevice(id.c_str(), &d);
    return d;
}

static void runSession(IMMDeviceEnumerator* en, Sender& tx, const RunParams& rp) {
    IMMDevice* dev = findDevice(en, rp.deviceId);
    if (!dev) { setStatus(L"Устройство не найдено — подключите его или выберите другое"); Sleep(1000); return; }
    std::wstring id = deviceId(dev), name = deviceName(dev);

    IAudioClient *cap = nullptr, *ren = nullptr;
    IAudioCaptureClient* capC = nullptr;
    IAudioRenderClient* renC = nullptr;
    WAVEFORMATEX* wfx = nullptr;
    HANDLE task = nullptr;
    HRESULT hr = S_OK;

    do {
        if (FAILED(hr = dev->Activate(kIID_IAudioClient, CLSCTX_ALL, nullptr, (void**)&cap))) break;
        if (FAILED(hr = cap->GetMixFormat(&wfx))) break;
        Format f = parseFormat(wfx);
        int rb = screamRateByte(f.rate);
        if (f.kind == SampleKind::Unknown) { setStatus(L"Неподдерживаемый формат устройства"); Sleep(2000); break; }
        if (rb < 0) { setStatus(fmt(L"Частота %u Гц не поддерживается Scream — выберите 44.1/48/88.2/96/176.4/192 кГц в свойствах устройства", f.rate)); Sleep(2000); break; }
        if (f.channels < 1 || f.channels > 8) { setStatus(fmt(L"Каналов %u — Scream поддерживает до 8", f.channels)); Sleep(2000); break; }

        const REFERENCE_TIME bufDur = 2000000;
        if (FAILED(hr = cap->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, bufDur, 0, wfx, nullptr))) break;
        if (FAILED(hr = cap->GetService(kIID_IAudioCaptureClient, (void**)&capC))) break;

        // тихий поток на то же устройство, чтобы loopback не замолкал в паузах
        UINT32 renFrames = 0;
        if (SUCCEEDED(dev->Activate(kIID_IAudioClient, CLSCTX_ALL, nullptr, (void**)&ren)) &&
            SUCCEEDED(ren->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, bufDur, 0, wfx, nullptr)) &&
            SUCCEEDED(ren->GetBufferSize(&renFrames)) &&
            SUCCEEDED(ren->GetService(kIID_IAudioRenderClient, (void**)&renC))) {
            BYTE* p = nullptr;
            if (SUCCEEDED(renC->GetBuffer(renFrames, &p))) renC->ReleaseBuffer(renFrames, AUDCLNT_BUFFERFLAGS_SILENT);
            ren->Start();
        } else { safeRelease(renC); safeRelease(ren); }

        tx.setFormat(rb, rp.bits, f.channels, f.mask);
        std::wstring head = fmt(L"%s\n%u Гц · %u кан. · %d бит → %s", name.c_str(), f.rate, f.channels, rp.bits, tx.target.c_str());
        setStatus(head);

        DWORD taskIdx = 0;
        task = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);
        if (FAILED(hr = cap->Start())) break;

        const int inBytes = f.blockAlign / f.channels;
        DWORD lastDefCheck = GetTickCount();
        double peak = 0;

        while (!g_stop) {
            UINT32 next = 0;
            if (FAILED(hr = capC->GetNextPacketSize(&next))) break;
            while (next > 0) {
                BYTE* data = nullptr; UINT32 frames = 0; DWORD flags = 0;
                if (FAILED(hr = capC->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) break;
                size_t samples = (size_t)frames * f.channels;
                if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                    tx.pending.insert(tx.pending.end(), samples * (rp.bits / 8), 0);
                } else {
                    const BYTE* p = data;
                    for (size_t i = 0; i < samples; ++i, p += inBytes) {
                        int32_t v = sampleToI32(p, f.kind);
                        double a = std::fabs((double)v) / 2147483648.0;
                        if (a > peak) peak = a;
                        appendSample(tx.pending, v, rp.bits);
                    }
                }
                capC->ReleaseBuffer(frames);
                if (FAILED(hr = capC->GetNextPacketSize(&next))) break;
            }
            if (FAILED(hr)) break;
            tx.flushFull();

            EnterCriticalSection(&g_cs); if (peak > g_peak) g_peak = peak; LeaveCriticalSection(&g_cs);
            peak = 0;

            if (renC) {
                UINT32 pad = 0;
                if (SUCCEEDED(ren->GetCurrentPadding(&pad)) && renFrames > pad) {
                    UINT32 fr = renFrames - pad; BYTE* p = nullptr;
                    if (SUCCEEDED(renC->GetBuffer(fr, &p))) renC->ReleaseBuffer(fr, AUDCLNT_BUFFERFLAGS_SILENT);
                }
            }
            DWORD now = GetTickCount();
            if (rp.deviceId.empty() && now - lastDefCheck > 1000) {
                lastDefCheck = now;
                IMMDevice* d = nullptr;
                if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &d))) {
                    bool changed = deviceId(d) != id; d->Release();
                    if (changed) break;
                }
            }
            Sleep(2);
        }
    } while (false);

    if (FAILED(hr) && !g_stop) {
        if (hr == AUDCLNT_E_DEVICE_INVALIDATED) setStatus(L"Устройство изменилось — переподключение…");
        else setStatus(fmt(L"Ошибка захвата 0x%08lX — переподключение…", (unsigned long)hr));
    }
    if (cap) cap->Stop();
    if (ren) ren->Stop();
    if (task) AvRevertMmThreadCharacteristics(task);
    safeRelease(capC); safeRelease(renC); safeRelease(cap); safeRelease(ren);
    if (wfx) CoTaskMemFree(wfx);
    dev->Release();
    if (!g_stop) Sleep(500);
}

static DWORD WINAPI workerProc(LPVOID) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    RunParams rp = g_run;
    Sender tx;
    std::wstring err;
    if (!tx.open(rp.ip, rp.port, err)) {
        setStatus(err);
        InterlockedExchange(&g_stop, 1);
        PostMessageW(g_wnd, WM_APP + 2, 0, 0);
        CoUninitialize();
        return 0;
    }
    IMMDeviceEnumerator* en = nullptr;
    if (SUCCEEDED(CoCreateInstance(kCLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL, kIID_IMMDeviceEnumerator, (void**)&en))) {
        while (!g_stop) runSession(en, tx, rp);
        en->Release();
    } else {
        setStatus(L"Нет доступа к аудиоподсистеме Windows");
    }
    tx.close();
    CoUninitialize();
    return 0;
}

// ---------------------------------------------------------------- окно
enum { ID_IP = 101, ID_DEV, ID_BITS, ID_START, ID_AUTORUN, ID_SENDSTART, ID_TIMER, ID_TRAY_OPEN, ID_TRAY_EXIT, ID_REFRESH };
static const UINT WM_TRAY = WM_APP + 1;

static HWND hIp, hDev, hBits, hStart, hStatus, hLevel, hRate, hAutorun, hSendStart;
static HFONT hFont, hFontBold;
static std::vector<DevInfo> g_devs;
static NOTIFYICONDATAW g_nid{};
static bool g_trayShown = false;
static int g_dpi = 96;
static int S(int v) { return MulDiv(v, g_dpi, 96); }

static bool isRunning() { return g_worker && WaitForSingleObject(g_worker, 0) == WAIT_TIMEOUT; }

static void fillDevices() {
    g_devs = listDevices();
    SendMessageW(hDev, CB_RESETCONTENT, 0, 0);
    SendMessageW(hDev, CB_ADDSTRING, 0, (LPARAM)L"Устройство вывода по умолчанию");
    int sel = 0;
    for (size_t i = 0; i < g_devs.size(); ++i) {
        SendMessageW(hDev, CB_ADDSTRING, 0, (LPARAM)g_devs[i].name.c_str());
        if (g_devs[i].id == g_set.deviceId) sel = (int)i + 1;
    }
    SendMessageW(hDev, CB_SETCURSEL, sel, 0);
}

static void readControls() {
    wchar_t buf[256]; GetWindowTextW(hIp, buf, 256);
    std::wstring ip = buf;
    while (!ip.empty() && iswspace(ip.back())) ip.pop_back();
    while (!ip.empty() && iswspace(ip.front())) ip.erase(ip.begin());
    g_set.ip = ip;
    int d = (int)SendMessageW(hDev, CB_GETCURSEL, 0, 0);
    g_set.deviceId = (d > 0 && d - 1 < (int)g_devs.size()) ? g_devs[d - 1].id : L"";
    int b = (int)SendMessageW(hBits, CB_GETCURSEL, 0, 0);
    g_set.bits = b == 0 ? 16 : b == 1 ? 24 : 32;
    g_set.sendOnStart = Button_GetCheck(hSendStart) == BST_CHECKED;
}

static void updateButtons() {
    bool run = isRunning();
    SetWindowTextW(hStart, run ? L"Стоп" : L"Старт");
    EnableWindow(hIp, !run); EnableWindow(hDev, !run); EnableWindow(hBits, !run);
    if (g_trayShown) {
        wcsncpy(g_nid.szTip, run ? L"Scream Sender — отправка" : L"Scream Sender — остановлено", 127);
        g_nid.uFlags = NIF_TIP; Shell_NotifyIconW(NIM_MODIFY, &g_nid);
    }
}

static void stopSending() {
    if (!g_worker) return;
    InterlockedExchange(&g_stop, 1);
    WaitForSingleObject(g_worker, 3000);
    CloseHandle(g_worker); g_worker = nullptr;
    setStatus(L"Остановлено");
    updateButtons();
}

static void startSending() {
    if (isRunning()) return;
    if (g_worker) { CloseHandle(g_worker); g_worker = nullptr; }
    readControls();
    saveSettings();
    g_run = {g_set.ip, g_set.deviceId, g_set.port, g_set.bits};
    InterlockedExchange64((LONG64*)&g_packets, 0);
    InterlockedExchange(&g_stop, 0);
    setStatus(L"Запуск…");
    g_worker = CreateThread(nullptr, 0, workerProc, nullptr, 0, nullptr);
    updateButtons();
}

static void trayAdd(HWND w) {
    if (g_trayShown) return;
    g_nid.cbSize = sizeof g_nid; g_nid.hWnd = w; g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAY;
    g_nid.hIcon = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON,
                                    GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    wcsncpy(g_nid.szTip, isRunning() ? L"Scream Sender — отправка" : L"Scream Sender — остановлено", 127);
    Shell_NotifyIconW(NIM_ADD, &g_nid);
    g_trayShown = true;
}
static void trayRemove() { if (g_trayShown) { Shell_NotifyIconW(NIM_DELETE, &g_nid); g_trayShown = false; } }
static void toTray(HWND w) { trayAdd(w); ShowWindow(w, SW_HIDE); }
static void fromTray(HWND w) { ShowWindow(w, SW_SHOW); ShowWindow(w, SW_RESTORE); SetForegroundWindow(w); }

static HWND mk(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, HWND parent, int id, HFONT font) {
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w), S(h), parent, (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)font, TRUE);
    return c;
}

static void createControls(HWND w) {
    LOGFONTW lf{}; lf.lfHeight = -MulDiv(10, g_dpi, 72); wcscpy(lf.lfFaceName, L"Segoe UI"); lf.lfQuality = CLEARTYPE_QUALITY;
    hFont = CreateFontIndirectW(&lf);
    lf.lfWeight = FW_SEMIBOLD; hFontBold = CreateFontIndirectW(&lf);

    mk(L"STATIC", L"Адрес Фокса (IP или имя):", 0, 16, 16, 300, 20, w, 0, hFont);
    hIp = mk(L"EDIT", g_set.ip.c_str(), WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL, 16, 38, 300, 26, w, ID_IP, hFont);
    SendMessageW(hIp, EM_SETCUEBANNER, TRUE, (LPARAM)L"например 192.168.4.19");
    hStart = mk(L"BUTTON", L"Старт", WS_TABSTOP | BS_DEFPUSHBUTTON, 328, 37, 116, 28, w, ID_START, hFontBold);

    mk(L"STATIC", L"Что передавать:", 0, 16, 76, 300, 20, w, 0, hFont);
    hDev = mk(L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, 16, 98, 372, 300, w, ID_DEV, hFont);
    hBits = mk(L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST, 394, 98, 50, 200, w, ID_BITS, hFont);
    SendMessageW(hBits, CB_ADDSTRING, 0, (LPARAM)L"16");
    SendMessageW(hBits, CB_ADDSTRING, 0, (LPARAM)L"24");
    SendMessageW(hBits, CB_ADDSTRING, 0, (LPARAM)L"32");
    SendMessageW(hBits, CB_SETCURSEL, g_set.bits == 16 ? 0 : g_set.bits == 24 ? 1 : 2, 0);

    hStatus = mk(L"STATIC", L"Остановлено", SS_LEFT, 16, 138, 428, 40, w, 0, hFont);
    hLevel = mk(PROGRESS_CLASSW, L"", PBS_SMOOTH, 16, 184, 340, 14, w, 0, hFont);
    SendMessageW(hLevel, PBM_SETRANGE, 0, MAKELPARAM(0, 600));
    hRate = mk(L"STATIC", L"", SS_RIGHT, 360, 182, 84, 20, w, 0, hFont);

    hSendStart = mk(L"BUTTON", L"Начинать отправку сразу при запуске", BS_AUTOCHECKBOX | WS_TABSTOP, 16, 212, 428, 22, w, ID_SENDSTART, hFont);
    hAutorun = mk(L"BUTTON", L"Запускать при входе в Windows (в трее)", BS_AUTOCHECKBOX | WS_TABSTOP, 16, 236, 428, 22, w, ID_AUTORUN, hFont);
    Button_SetCheck(hSendStart, g_set.sendOnStart ? BST_CHECKED : BST_UNCHECKED);
    Button_SetCheck(hAutorun, autostartEnabled() ? BST_CHECKED : BST_UNCHECKED);
    mk(L"STATIC", L"Громкость Windows держите на 100 % — громкость регулируется на усилителе. Свернуть — в трей.",
       SS_LEFT, 16, 264, 428, 36, w, 0, hFont);

    fillDevices();
}

static LRESULT CALLBACK wndProc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_CREATE:
        g_wnd = w;
        createControls(w);
        SetTimer(w, ID_TIMER, 250, nullptr);
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case ID_START:
            if (isRunning()) stopSending();
            else {
                startSending();
            }
            return 0;
        case ID_DEV:
            if (HIWORD(wp) == CBN_DROPDOWN) { readControls(); fillDevices(); }
            return 0;
        case ID_AUTORUN: setAutostart(Button_GetCheck(hAutorun) == BST_CHECKED); return 0;
        case ID_SENDSTART: readControls(); saveSettings(); return 0;
        case ID_TRAY_OPEN: fromTray(w); return 0;
        case ID_TRAY_EXIT: DestroyWindow(w); return 0;
        }
        break;
    case WM_TIMER: {
        static uint64_t lastPk = 0; static DWORD lastT = GetTickCount();
        std::wstring s; double pk;
        EnterCriticalSection(&g_cs); s = g_status; pk = g_peak; g_peak = 0; LeaveCriticalSection(&g_cs);
        wchar_t cur[512]; GetWindowTextW(hStatus, cur, 512);
        if (s != cur) SetWindowTextW(hStatus, s.c_str());
        bool run = isRunning();
        // уровень в дБ: шкала −60..0 дБ
        int pos = 0;
        if (run && pk > 0) { double db = 20.0 * std::log10(pk); pos = (int)((db + 60.0) * 10.0); if (pos < 0) pos = 0; if (pos > 600) pos = 600; }
        SendMessageW(hLevel, PBM_SETPOS, pos, 0);
        DWORD now = GetTickCount();
        if (now - lastT >= 1000) {
            uint64_t p = (uint64_t)InterlockedCompareExchange64((LONG64*)&g_packets, 0, 0);
            double pps = (p >= lastPk ? p - lastPk : 0) * 1000.0 / (now - lastT);
            SetWindowTextW(hRate, run ? fmt(L"%.0f пак/с", pps).c_str() : L"");
            lastPk = p; lastT = now;
        }
        static bool wasRun = false;
        if (wasRun != run) { wasRun = run; updateButtons(); }
        return 0;
    }
    case WM_APP + 2: updateButtons(); return 0;
    case WM_SIZE:
        if (wp == SIZE_MINIMIZED) { toTray(w); return 0; }
        break;
    case WM_TRAY:
        if (LOWORD(lp) == WM_LBUTTONUP || LOWORD(lp) == WM_LBUTTONDBLCLK) { fromTray(w); return 0; }
        if (LOWORD(lp) == WM_RBUTTONUP) {
            HMENU menu = CreatePopupMenu();
            AppendMenuW(menu, MF_STRING, ID_TRAY_OPEN, L"Открыть");
            AppendMenuW(menu, MF_STRING, ID_START, isRunning() ? L"Остановить отправку" : L"Начать отправку");
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING, ID_TRAY_EXIT, L"Выход");
            POINT pt; GetCursorPos(&pt); SetForegroundWindow(w);
            TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, w, nullptr);
            DestroyMenu(menu);
            return 0;
        }
        break;
    case WM_CTLCOLORSTATIC: {
        HDC dc = (HDC)wp; SetBkMode(dc, TRANSPARENT);
        return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
    }
    case WM_DESTROY:
        KillTimer(w, ID_TIMER);
        readControls(); saveSettings();
        stopSending();
        trayRemove();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR cmdLine, int show) {
    // один экземпляр: повторный запуск показывает уже открытое окно
    HANDLE mtx = CreateMutexW(nullptr, TRUE, L"Local\\DigiFoxScreamSender");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND other = FindWindowW(L"DigiFoxScreamSender", nullptr);
        if (other) { ShowWindow(other, SW_SHOW); ShowWindow(other, SW_RESTORE); SetForegroundWindow(other); }
        return 0;
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    InitializeCriticalSection(&g_cs);
    INITCOMMONCONTROLSEX icc{sizeof icc, ICC_STANDARD_CLASSES | ICC_PROGRESS_CLASS};
    InitCommonControlsEx(&icc);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa);
    timeBeginPeriod(1);

    loadSettings();
    bool tray = wcsstr(cmdLine, L"--tray") != nullptr;

    HDC sdc = GetDC(nullptr); g_dpi = GetDeviceCaps(sdc, LOGPIXELSY); ReleaseDC(nullptr, sdc);

    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = wndProc; wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(IDI_APP));
    wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    wc.lpszClassName = L"DigiFoxScreamSender";
    RegisterClassExW(&wc);

    RECT r{0, 0, S(460), S(310)};
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&r, style, FALSE);
    HWND w = CreateWindowExW(0, wc.lpszClassName, kAppName, style, CW_USEDEFAULT, CW_USEDEFAULT,
                             r.right - r.left, r.bottom - r.top, nullptr, nullptr, inst, nullptr);

    if (tray) toTray(w); else { ShowWindow(w, show); UpdateWindow(w); }
    if ((tray || g_set.sendOnStart) && !g_set.ip.empty()) startSending();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        if (!IsDialogMessageW(w, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    }
    timeEndPeriod(1);
    WSACleanup();
    CoUninitialize();
    if (mtx) { ReleaseMutex(mtx); CloseHandle(mtx); }
    return 0;
}
