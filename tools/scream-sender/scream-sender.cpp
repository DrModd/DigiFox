// scream-sender — отправитель Scream для Windows 10/11 без драйвера.
// Захватывает звук выбранного устройства вывода через WASAPI loopback
// и шлёт его в сеть протоколом Scream (5-байтовый заголовок + 1152 байта PCM),
// совместимо со стандартными приёмниками Scream (Receivers/unix и др.).
//
// Сборка (MinGW-w64):
//   x86_64-w64-mingw32-g++ -O2 -s -static -o scream-sender.exe scream-sender.cpp
//     -lole32 -lws2_32 -lavrt -lshell32 -lwinmm
// Сборка (MSVC):
//   cl /O2 /EHsc scream-sender.cpp ole32.lib ws2_32.lib avrt.lib shell32.lib winmm.lib
//
// Лицензия: MIT.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <mmreg.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <shellapi.h>
#include <timeapi.h>
#include <propsys.h>

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

// ---------------------------------------------------------------- GUID-ы
// Объявлены вручную, чтобы не зависеть от особенностей заголовков MinGW/MSVC.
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

// ---------------------------------------------------------------- настройки
struct Options {
    std::wstring device;          // пусто = устройство по умолчанию
    std::string  ip   = "239.255.77.77";
    int          port = 4010;
    int          bits = 32;       // 16 / 24 / 32
    int          ttl  = 1;
    std::string  bindIp;          // локальный интерфейс (необязательно)
    bool         list = false;
    bool         quiet = false;
};

static Options g_opt;
static volatile LONG g_stop = 0;

static const size_t kPayload = 1152;   // как в оригинальном драйвере Scream

// ---------------------------------------------------------------- вывод UTF-8
static std::string toUtf8(const wchar_t* w) {
    if (!w) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
    return s;
}

template <class T> static void safeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

static BOOL WINAPI ctrlHandler(DWORD) {
    InterlockedExchange(&g_stop, 1);
    return TRUE;
}

// ---------------------------------------------------------------- устройства
static std::wstring deviceName(IMMDevice* dev) {
    std::wstring name = L"(без имени)";
    IPropertyStore* ps = nullptr;
    if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &ps))) {
        PROPVARIANT v; PropVariantInit(&v);
        if (SUCCEEDED(ps->GetValue(kPKEY_FriendlyName, &v)) && v.vt == VT_LPWSTR && v.pwszVal)
            name = v.pwszVal;
        PropVariantClear(&v);
        ps->Release();
    }
    return name;
}

static std::wstring deviceId(IMMDevice* dev) {
    std::wstring id;
    LPWSTR p = nullptr;
    if (SUCCEEDED(dev->GetId(&p)) && p) { id = p; CoTaskMemFree(p); }
    return id;
}

static std::wstring lower(std::wstring s) {
    CharLowerBuffW(&s[0], (DWORD)s.size());
    return s;
}

static void listDevices(IMMDeviceEnumerator* en) {
    IMMDeviceCollection* col = nullptr;
    if (FAILED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col))) {
        printf("Не удалось получить список устройств\n");
        return;
    }
    std::wstring defId;
    IMMDevice* def = nullptr;
    if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &def))) { defId = deviceId(def); def->Release(); }

    UINT n = 0; col->GetCount(&n);
    printf("Устройства вывода:\n");
    for (UINT i = 0; i < n; ++i) {
        IMMDevice* d = nullptr;
        if (FAILED(col->Item(i, &d))) continue;
        bool isDef = deviceId(d) == defId;
        printf("  %u: %s%s\n", i, toUtf8(deviceName(d).c_str()).c_str(), isDef ? "  [по умолчанию]" : "");
        d->Release();
    }
    col->Release();
}

// Ищет устройство по номеру из --list или по части имени (без учёта регистра).
static IMMDevice* findDevice(IMMDeviceEnumerator* en, const std::wstring& what) {
    if (what.empty()) {
        IMMDevice* d = nullptr;
        en->GetDefaultAudioEndpoint(eRender, eConsole, &d);
        return d;
    }
    IMMDeviceCollection* col = nullptr;
    if (FAILED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col))) return nullptr;
    UINT n = 0; col->GetCount(&n);

    bool numeric = !what.empty();
    for (wchar_t c : what) if (c < L'0' || c > L'9') { numeric = false; break; }

    IMMDevice* found = nullptr;
    if (numeric) {
        UINT idx = (UINT)wcstoul(what.c_str(), nullptr, 10);
        if (idx < n) col->Item(idx, &found);
    } else {
        std::wstring needle = lower(what);
        for (UINT i = 0; i < n && !found; ++i) {
            IMMDevice* d = nullptr;
            if (FAILED(col->Item(i, &d))) continue;
            if (lower(deviceName(d)).find(needle) != std::wstring::npos) found = d;
            else d->Release();
        }
    }
    col->Release();
    return found;
}

// ---------------------------------------------------------------- формат
enum class SampleKind { Float32, Int16, Int24, Int32, Unknown };

struct Format {
    SampleKind kind = SampleKind::Unknown;
    UINT32 rate = 0;
    UINT16 channels = 0;
    UINT16 blockAlign = 0;
    DWORD  mask = 0;
};

static Format parseFormat(const WAVEFORMATEX* w) {
    Format f;
    f.rate = w->nSamplesPerSec;
    f.channels = w->nChannels;
    f.blockAlign = w->nBlockAlign;
    bool isFloat = false, isPcm = false;
    if (w->wFormatTag == WAVE_FORMAT_EXTENSIBLE && w->cbSize >= 22) {
        const WAVEFORMATEXTENSIBLE* e = (const WAVEFORMATEXTENSIBLE*)w;
        isFloat = IsEqualGUID(e->SubFormat, kSUBTYPE_IEEE_FLOAT);
        isPcm   = IsEqualGUID(e->SubFormat, kSUBTYPE_PCM);
        f.mask  = e->dwChannelMask;
    } else {
        isFloat = w->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
        isPcm   = w->wFormatTag == WAVE_FORMAT_PCM;
    }
    if (isFloat && w->wBitsPerSample == 32) f.kind = SampleKind::Float32;
    else if (isPcm && w->wBitsPerSample == 16) f.kind = SampleKind::Int16;
    else if (isPcm && w->wBitsPerSample == 24) f.kind = SampleKind::Int24;
    else if (isPcm && w->wBitsPerSample == 32) f.kind = SampleKind::Int32;

    if (f.mask == 0) {
        switch (f.channels) {
            case 1: f.mask = 0x4; break;                 // FC
            case 2: f.mask = 0x3; break;                 // FL FR
            case 4: f.mask = 0x33; break;                // квадро
            case 6: f.mask = 0x3F; break;                // 5.1
            case 8: f.mask = 0x63F; break;               // 7.1
            default: f.mask = (1u << f.channels) - 1; break;
        }
    }
    return f;
}

static const char* kindName(SampleKind k) {
    switch (k) {
        case SampleKind::Float32: return "float32";
        case SampleKind::Int16:   return "int16";
        case SampleKind::Int24:   return "int24";
        case SampleKind::Int32:   return "int32";
        default:                  return "?";
    }
}

// Байт частоты в заголовке Scream: бит 7 — база (0 = 48 кГц, 1 = 44.1 кГц),
// биты 0..6 — множитель. Возвращает -1, если частоту закодировать нельзя.
static int screamRateByte(UINT32 rate) {
    if (rate % 44100 == 0 && rate / 44100 >= 1 && rate / 44100 <= 127) return 0x80 | (rate / 44100);
    if (rate % 48000 == 0 && rate / 48000 >= 1 && rate / 48000 <= 127) return (int)(rate / 48000);
    return -1;
}

// Один отсчёт любого входного формата -> int32 (выравнивание по старшему биту).
static inline int32_t sampleToI32(const BYTE* p, SampleKind k) {
    switch (k) {
        case SampleKind::Float32: {
            float f; memcpy(&f, p, 4);
            double v = (double)f * 2147483648.0;
            if (!(v == v)) return 0;                      // NaN
            v += (v < 0) ? -0.5 : 0.5;                    // округление
            if (v >= 2147483647.0) return INT32_MAX;
            if (v <= -2147483648.0) return INT32_MIN;
            return (int32_t)v;
        }
        case SampleKind::Int16: {
            int16_t s; memcpy(&s, p, 2);
            return (int32_t)((uint32_t)(uint16_t)s << 16);
        }
        case SampleKind::Int24:
            return (int32_t)(((uint32_t)p[0] << 8) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 24));
        case SampleKind::Int32: {
            int32_t s; memcpy(&s, p, 4);
            return s;
        }
        default: return 0;
    }
}

static void appendSample(std::vector<BYTE>& out, int32_t s, int bits) {
    uint32_t u = (uint32_t)s;
    if (bits == 16) {
        out.push_back((BYTE)(u >> 16)); out.push_back((BYTE)(u >> 24));
    } else if (bits == 24) {
        out.push_back((BYTE)(u >> 8)); out.push_back((BYTE)(u >> 16)); out.push_back((BYTE)(u >> 24));
    } else {
        out.push_back((BYTE)u); out.push_back((BYTE)(u >> 8));
        out.push_back((BYTE)(u >> 16)); out.push_back((BYTE)(u >> 24));
    }
}

// ---------------------------------------------------------------- сеть
struct Sender {
    SOCKET s = INVALID_SOCKET;
    sockaddr_in dst{};
    BYTE header[5]{};
    std::vector<BYTE> pending;
    uint64_t packets = 0;

    bool open() {
        s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET) { printf("socket() ошибка %d\n", WSAGetLastError()); return false; }

        dst.sin_family = AF_INET;
        dst.sin_port = htons((u_short)g_opt.port);
        if (inet_pton(AF_INET, g_opt.ip.c_str(), &dst.sin_addr) != 1) {
            // имя хоста (в т.ч. digifox.local — mDNS в Windows 10/11 работает штатно)
            addrinfo hints{}, *res = nullptr;
            hints.ai_family = AF_INET; hints.ai_socktype = SOCK_DGRAM;
            if (getaddrinfo(g_opt.ip.c_str(), nullptr, &hints, &res) != 0 || !res) {
                printf("Не удалось найти адрес: %s\n", g_opt.ip.c_str()); return false;
            }
            dst.sin_addr = ((sockaddr_in*)res->ai_addr)->sin_addr;
            freeaddrinfo(res);
            char buf[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &dst.sin_addr, buf, sizeof buf);
            printf("%s -> %s\n", g_opt.ip.c_str(), buf);
        }

        in_addr local{};
        bool haveLocal = false;
        if (!g_opt.bindIp.empty()) {
            if (inet_pton(AF_INET, g_opt.bindIp.c_str(), &local) != 1) {
                printf("Неверный локальный адрес: %s\n", g_opt.bindIp.c_str()); return false;
            }
            haveLocal = true;
            sockaddr_in b{}; b.sin_family = AF_INET; b.sin_addr = local; b.sin_port = 0;
            if (bind(s, (sockaddr*)&b, sizeof b) != 0) {
                printf("bind(%s) ошибка %d\n", g_opt.bindIp.c_str(), WSAGetLastError()); return false;
            }
        }

        uint8_t first = (uint8_t)(ntohl(dst.sin_addr.s_addr) >> 24);
        if (first >= 224 && first <= 239) {
            DWORD ttl = (DWORD)g_opt.ttl;
            setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL, (const char*)&ttl, sizeof ttl);
            if (haveLocal)
                setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, (const char*)&local, sizeof local);
        }
        return true;
    }

    void close() { if (s != INVALID_SOCKET) { closesocket(s); s = INVALID_SOCKET; } }

    void setFormat(int rateByte, int bits, int channels, DWORD mask) {
        header[0] = (BYTE)rateByte;
        header[1] = (BYTE)bits;
        header[2] = (BYTE)channels;
        header[3] = (BYTE)(mask & 0xFF);
        header[4] = (BYTE)((mask >> 8) & 0xFF);
        pending.clear();
    }

    void flushFull() {
        BYTE pkt[5 + kPayload];
        memcpy(pkt, header, 5);
        size_t off = 0;
        while (pending.size() - off >= kPayload) {
            memcpy(pkt + 5, pending.data() + off, kPayload);
            sendto(s, (const char*)pkt, (int)sizeof pkt, 0, (sockaddr*)&dst, sizeof dst);
            off += kPayload;
            ++packets;
        }
        if (off) pending.erase(pending.begin(), pending.begin() + off);
    }
};

// ---------------------------------------------------------------- сессия захвата
// Возвращает true, если нужно переподключиться (смена устройства/формата),
// false — если пользователь попросил выход.
static bool runSession(IMMDeviceEnumerator* en, Sender& tx) {
    IMMDevice* dev = findDevice(en, g_opt.device);
    if (!dev) {
        printf("Устройство %s не найдено, жду...\n",
               g_opt.device.empty() ? "по умолчанию" : ("\"" + toUtf8(g_opt.device.c_str()) + "\"").c_str());
        for (int i = 0; i < 20 && !g_stop; ++i) Sleep(100);
        return !g_stop;
    }

    std::wstring id = deviceId(dev);
    std::wstring name = deviceName(dev);

    IAudioClient* cap = nullptr;
    IAudioClient* ren = nullptr;
    IAudioCaptureClient* capC = nullptr;
    IAudioRenderClient* renC = nullptr;
    WAVEFORMATEX* wfx = nullptr;
    HANDLE task = nullptr;
    bool again = true;
    HRESULT hr;

    do {
        hr = dev->Activate(kIID_IAudioClient, CLSCTX_ALL, nullptr, (void**)&cap);
        if (FAILED(hr)) { printf("Activate(capture) ошибка 0x%08lX\n", hr); break; }
        hr = cap->GetMixFormat(&wfx);
        if (FAILED(hr)) { printf("GetMixFormat ошибка 0x%08lX\n", hr); break; }

        Format f = parseFormat(wfx);
        int rb = screamRateByte(f.rate);
        if (f.kind == SampleKind::Unknown) { printf("Неподдерживаемый формат микшера\n"); Sleep(2000); break; }
        if (rb < 0) {
            printf("Частота %u Гц не кодируется в Scream (нужна кратная 44100 или 48000). "
                   "Поменяй частоту устройства в настройках звука Windows.\n", f.rate);
            Sleep(2000); break;
        }
        if (f.channels < 1 || f.channels > 8) { printf("Каналов %u — Scream поддерживает до 8\n", f.channels); Sleep(2000); break; }

        const REFERENCE_TIME bufDur = 2000000; // 200 мс
        hr = cap->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, bufDur, 0, wfx, nullptr);
        if (FAILED(hr)) { printf("Initialize(loopback) ошибка 0x%08lX\n", hr); break; }
        hr = cap->GetService(kIID_IAudioCaptureClient, (void**)&capC);
        if (FAILED(hr)) { printf("GetService(capture) ошибка 0x%08lX\n", hr); break; }

        // Тихий поток на то же устройство: без него loopback ничего не отдаёт,
        // когда никто не играет, и приёмник видит обрывы потока.
        UINT32 renFrames = 0;
        if (SUCCEEDED(dev->Activate(kIID_IAudioClient, CLSCTX_ALL, nullptr, (void**)&ren)) &&
            SUCCEEDED(ren->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, bufDur, 0, wfx, nullptr)) &&
            SUCCEEDED(ren->GetBufferSize(&renFrames)) &&
            SUCCEEDED(ren->GetService(kIID_IAudioRenderClient, (void**)&renC))) {
            BYTE* p = nullptr;
            if (SUCCEEDED(renC->GetBuffer(renFrames, &p))) renC->ReleaseBuffer(renFrames, AUDCLNT_BUFFERFLAGS_SILENT);
            ren->Start();
        } else {
            safeRelease(renC); safeRelease(ren);
            printf("Предупреждение: не удалось запустить тихий поток, в паузах поток будет прерываться\n");
        }

        tx.setFormat(rb, g_opt.bits, f.channels, f.mask);
        printf("Устройство: %s\n", toUtf8(name.c_str()).c_str());
        printf("Формат: %u Гц, %u кан., %s -> %d бит, маска 0x%lX\n",
               f.rate, f.channels, kindName(f.kind), g_opt.bits, (unsigned long)f.mask);
        printf("Отправка: %s:%d%s\n", g_opt.ip.c_str(), g_opt.port,
               g_opt.bindIp.empty() ? "" : (" через " + g_opt.bindIp).c_str());
        printf("Работаю. Ctrl+C — выход.\n");

        DWORD taskIdx = 0;
        task = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);

        hr = cap->Start();
        if (FAILED(hr)) { printf("Start ошибка 0x%08lX\n", hr); break; }

        const int inBytes = f.blockAlign / f.channels;
        DWORD lastDefCheck = GetTickCount();
        DWORD lastStat = GetTickCount();
        uint64_t lastPackets = tx.packets;

        while (!g_stop) {
            UINT32 next = 0;
            hr = capC->GetNextPacketSize(&next);
            if (FAILED(hr)) break;
            while (next > 0) {
                BYTE* data = nullptr; UINT32 frames = 0; DWORD flags = 0;
                hr = capC->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
                if (FAILED(hr)) break;
                size_t samples = (size_t)frames * f.channels;
                tx.pending.reserve(tx.pending.size() + samples * (g_opt.bits / 8));
                if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                    tx.pending.insert(tx.pending.end(), samples * (g_opt.bits / 8), 0);
                } else {
                    const BYTE* p = data;
                    for (size_t i = 0; i < samples; ++i, p += inBytes)
                        appendSample(tx.pending, sampleToI32(p, f.kind), g_opt.bits);
                }
                capC->ReleaseBuffer(frames);
                hr = capC->GetNextPacketSize(&next);
                if (FAILED(hr)) break;
            }
            if (FAILED(hr)) break;
            tx.flushFull();

            if (renC) {
                UINT32 pad = 0;
                if (SUCCEEDED(ren->GetCurrentPadding(&pad)) && renFrames > pad) {
                    UINT32 freeF = renFrames - pad;
                    BYTE* p = nullptr;
                    if (SUCCEEDED(renC->GetBuffer(freeF, &p))) renC->ReleaseBuffer(freeF, AUDCLNT_BUFFERFLAGS_SILENT);
                }
            }

            DWORD now = GetTickCount();
            if (g_opt.device.empty() && now - lastDefCheck > 1000) {
                lastDefCheck = now;
                IMMDevice* d = nullptr;
                if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &d))) {
                    bool changed = deviceId(d) != id;
                    d->Release();
                    if (changed) { printf("Сменилось устройство по умолчанию, переподключаюсь\n"); break; }
                }
            }
            if (!g_opt.quiet && now - lastStat > 5000) {
                double pps = (tx.packets - lastPackets) * 1000.0 / (now - lastStat);
                printf("\rпакетов: %llu (%.0f/с)   ", (unsigned long long)tx.packets, pps);
                fflush(stdout);
                lastStat = now; lastPackets = tx.packets;
            }
            Sleep(2);
        }
        if (FAILED(hr)) {
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED) printf("\nУстройство изменилось (формат/отключение), переподключаюсь\n");
            else printf("\nОшибка захвата 0x%08lX, переподключаюсь\n", hr);
        }
    } while (false);

    if (cap) cap->Stop();
    if (ren) ren->Stop();
    if (task) AvRevertMmThreadCharacteristics(task);
    safeRelease(capC); safeRelease(renC);
    safeRelease(cap);  safeRelease(ren);
    if (wfx) CoTaskMemFree(wfx);
    dev->Release();

    if (g_stop) again = false;
    else for (int i = 0; i < 5 && !g_stop; ++i) Sleep(100);
    return again && !g_stop;
}

// ---------------------------------------------------------------- запоминание настроек
// scream-sender.ini рядом с exe: key=value, UTF-8.
static std::wstring iniPath() {
    wchar_t buf[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring p(buf, n);
    size_t slash = p.find_last_of(L"\\/");
    return (slash == std::wstring::npos ? L"" : p.substr(0, slash + 1)) + L"scream-sender.ini";
}

static void loadIni() {
    FILE* f = _wfopen(iniPath().c_str(), L"rb");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        std::string l(line);
        while (!l.empty() && (l.back() == '\n' || l.back() == '\r' || l.back() == ' ')) l.pop_back();
        size_t eq = l.find('=');
        if (eq == std::string::npos) continue;
        std::string k = l.substr(0, eq), v = l.substr(eq + 1);
        if (k == "ip") g_opt.ip = v;
        else if (k == "port") g_opt.port = atoi(v.c_str());
        else if (k == "bits") g_opt.bits = atoi(v.c_str());
        else if (k == "ttl") g_opt.ttl = atoi(v.c_str());
        else if (k == "bind") g_opt.bindIp = v;
        else if (k == "device") {
            int n = MultiByteToWideChar(CP_UTF8, 0, v.c_str(), -1, nullptr, 0);
            std::wstring w(n > 0 ? n - 1 : 0, L'\0');
            if (n > 1) MultiByteToWideChar(CP_UTF8, 0, v.c_str(), -1, &w[0], n);
            g_opt.device = w;
        }
    }
    fclose(f);
}

static void saveIni() {
    FILE* f = _wfopen(iniPath().c_str(), L"wb");
    if (!f) { printf("Не удалось сохранить настройки в scream-sender.ini\n"); return; }
    fprintf(f, "ip=%s\r\nport=%d\r\nbits=%d\r\nttl=%d\r\nbind=%s\r\ndevice=%s\r\n",
            g_opt.ip.c_str(), g_opt.port, g_opt.bits, g_opt.ttl, g_opt.bindIp.c_str(),
            toUtf8(g_opt.device.c_str()).c_str());
    fclose(f);
}

// ---------------------------------------------------------------- main
static void usage() {
    printf(
        "scream-sender — отправитель Scream через WASAPI loopback (без драйвера)\n\n"
        "  -l, --list             список устройств вывода\n"
        "  -d, --device <N|имя>   устройство: номер из --list или часть имени\n"
        "                         (по умолчанию — устройство вывода Windows по умолчанию)\n"
        "  -i, --ip <адрес>       адрес получателя (по умолчанию 239.255.77.77, multicast);\n"
        "                         можно указать IP или имя приёмника для unicast\n"
        "  -p, --port <порт>      порт (по умолчанию 4010)\n"
        "  -b, --bits <16|24|32>  разрядность в сети (по умолчанию 32)\n"
        "\nПараметры, заданные в командной строке, запоминаются в scream-sender.ini рядом с exe,\n"
        "так что дальше достаточно запускать двойным кликом. --reset — забыть их.\n"
        "  -n, --bind <IP>        локальный интерфейс для отправки\n"
        "  -t, --ttl <N>          TTL для multicast (по умолчанию 1)\n"
        "  -q, --quiet            не печатать статистику\n"
        "  -h, --help             эта справка\n");
}

int main() {
    SetConsoleOutputCP(CP_UTF8);

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    bool reset = false, changed = false;
    for (int i = 1; i < argc; ++i)
        if (wcscmp(argv[i], L"--reset") == 0) reset = true;
    if (reset) { DeleteFileW(iniPath().c_str()); printf("Сохранённые настройки удалены.\n"); }
    else loadIni();
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        auto val = [&](const wchar_t* n) -> std::wstring {
            if (i + 1 >= argc) { printf("Не хватает значения для %s\n", toUtf8(n).c_str()); exit(1); }
            return argv[++i];
        };
        if (a == L"-l" || a == L"--list") g_opt.list = true;
        else if (a == L"-d" || a == L"--device") { g_opt.device = val(a.c_str()); changed = true; }
        else if (a == L"-i" || a == L"--ip") { g_opt.ip = toUtf8(val(a.c_str()).c_str()); changed = true; }
        else if (a == L"-p" || a == L"--port") { g_opt.port = _wtoi(val(a.c_str()).c_str()); changed = true; }
        else if (a == L"-b" || a == L"--bits") { g_opt.bits = _wtoi(val(a.c_str()).c_str()); changed = true; }
        else if (a == L"-n" || a == L"--bind") { g_opt.bindIp = toUtf8(val(a.c_str()).c_str()); changed = true; }
        else if (a == L"-t" || a == L"--ttl") { g_opt.ttl = _wtoi(val(a.c_str()).c_str()); changed = true; }
        else if (a == L"-q" || a == L"--quiet") g_opt.quiet = true;
        else if (a == L"--reset") {}
        else if (a == L"-h" || a == L"--help" || a == L"/?") { usage(); return 0; }
        else { printf("Неизвестный параметр: %s\n\n", toUtf8(a.c_str()).c_str()); usage(); return 1; }
    }
    LocalFree(argv);

    if (g_opt.bits != 16 && g_opt.bits != 24 && g_opt.bits != 32) { printf("--bits: только 16, 24 или 32\n"); return 1; }
    if (g_opt.port <= 0 || g_opt.port > 65535) { printf("Неверный порт\n"); return 1; }
    if (changed) { saveIni(); printf("Настройки запомнены (scream-sender.ini).\n"); }

    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) { printf("CoInitializeEx ошибка\n"); return 1; }
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(kCLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL, kIID_IMMDeviceEnumerator, (void**)&en))) {
        printf("Нет доступа к аудиоподсистеме Windows\n"); return 1;
    }

    if (g_opt.list) { listDevices(en); en->Release(); CoUninitialize(); return 0; }

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { printf("WSAStartup ошибка\n"); return 1; }
    Sender tx;
    if (!tx.open()) { WSACleanup(); return 1; }

    SetConsoleCtrlHandler(ctrlHandler, TRUE);
    timeBeginPeriod(1);

    while (runSession(en, tx)) {}

    timeEndPeriod(1);
    printf("\nВыход.\n");
    tx.close();
    WSACleanup();
    en->Release();
    CoUninitialize();
    return 0;
}
