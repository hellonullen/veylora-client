#include "stdafx.h"
#include "Core/Utilities/VeyloraGuard.h"

#include "Core/Content/ContentStore.h"
#include "Core/Platform/Quit.h"
#include "Network/Server/WSclient.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <string>
#include <thread>

#ifdef _WIN32
#include <tlhelp32.h>
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#endif
#endif

extern BOOL g_bGameServerConnected;

namespace
{
constexpr std::array<BYTE, 4> kSerialMagic = {0xF3, 0xE2, 0x97, 0x93};
constexpr uint32_t kHeartbeatSalt = 0x5645594Cu; // "VEYL"
constexpr uint64_t kHeartbeatIntervalMs = 20000;
constexpr uint64_t kScanIntervalMs = 5000;

std::mutex g_guardMutex;
std::condition_variable g_guardCv;
std::thread g_guardThread;
std::atomic<bool> g_initialized{false};
std::atomic<bool> g_stopping{false};
std::atomic<bool> g_filesOk{true};
std::atomic<uint8_t> g_detectedReason{0};
std::atomic<uint8_t> g_heartbeatCounter{0};
bool g_cheatActionTriggered = false;
uint64_t g_lastHeartbeatMs = 0;

std::array<BYTE, 12> g_hwidBytes12{};
std::once_flag g_hwidOnce;

void Fnv1aUpdate(uint64_t& h, const void* data, size_t len)
{
    const auto* bytes = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; ++i)
    {
        h ^= bytes[i];
        h *= 1099511628211ULL;
    }
}

uint32_t ComputeTokenForMeta(const BYTE hwid12[12], uint8_t meta)
{
    uint32_t hash = 2166136261u ^ kHeartbeatSalt;
    for (int i = 0; i < 12; ++i)
    {
        hash ^= hwid12[i];
        hash *= 16777619u;
    }

    hash ^= meta;
    hash *= 16777619u;
    hash ^= (hash >> 15);
    hash *= 0x85EBCA6Bu;
    hash ^= (hash >> 13);
    hash *= 0xC2B2AE35u;
    hash ^= (hash >> 16);
    return (hash & 0xFFFFFF00u) | meta;
}

uint64_t NowMonotonicMs()
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

void EnsureHwidComputed()
{
    std::call_once(g_hwidOnce,
                   []
                   {
                       uint64_t h1 = 14695981039346656037ULL;
                       uint64_t h2 = 0x9E3779B97F4A7C15ULL;

#ifdef _WIN32
                       HKEY hKey = nullptr;
                       if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Cryptography", 0,
                                         KEY_READ | KEY_WOW64_64KEY, &hKey) == ERROR_SUCCESS)
                       {
                           wchar_t guidBuf[128]{};
                           DWORD bufSize = sizeof(guidBuf);
                           DWORD type = 0;
                           if (RegQueryValueExW(hKey, L"MachineGuid", nullptr, &type, reinterpret_cast<LPBYTE>(guidBuf),
                                                &bufSize) == ERROR_SUCCESS &&
                               bufSize > 0)
                           {
                               Fnv1aUpdate(h1, guidBuf, bufSize);
                               Fnv1aUpdate(h2, guidBuf, bufSize);
                           }
                           RegCloseKey(hKey);
                       }

                       DWORD volumeSerial = 0;
                       if (GetVolumeInformationW(L"C:\\", nullptr, 0, &volumeSerial, nullptr, nullptr, nullptr, 0))
                       {
                           Fnv1aUpdate(h1, &volumeSerial, sizeof(volumeSerial));
                       }

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
                       int cpuInfo[4]{};
                       __cpuid(cpuInfo, 0);
                       Fnv1aUpdate(h2, cpuInfo, sizeof(cpuInfo));
                       __cpuid(cpuInfo, 1);
                       cpuInfo[1] &= 0x00FFFFFF; // mask variable APIC ID
                       Fnv1aUpdate(h2, cpuInfo, sizeof(cpuInfo));
#endif
#else
        constexpr const char kFallbackSeed[] = "VeyloraNonWin32Fallback";
        Fnv1aUpdate(h1, kFallbackSeed, sizeof(kFallbackSeed) - 1);
        Fnv1aUpdate(h2, kFallbackSeed, sizeof(kFallbackSeed) - 1);
#endif

                       // Guarantee non-zero 12-byte fingerprint
                       h1 ^= 0x5645594C4F524131ULL;
                       h2 ^= 0x4755415244323032ULL;
                       std::memcpy(g_hwidBytes12.data(), &h1, 8);
                       std::memcpy(g_hwidBytes12.data() + 8, &h2, 4);

                       bool allZero = true;
                       for (BYTE b : g_hwidBytes12)
                       {
                           if (b != 0)
                           {
                               allZero = false;
                               break;
                           }
                       }
                       if (allZero)
                       {
                           g_hwidBytes12[0] = 0x56;
                       }
                   });
}

bool CheckCriticalDataFiles()
{
    static constexpr const char* kCriticalFiles[] = {
        "Data/World1/EncTerrain1.att",
        "Data/World7/EncTerrain7.att",
        "Data/World31/EncTerrain31.att",
        "Data/Items/Group12_Wing.json",
    };

    if (Content::List("Data").empty())
    {
        return true;
    }

    for (const char* rawPath : kCriticalFiles)
    {
        const auto path = Content::Path::From(rawPath);
        if (!path || !Content::Exists(*path))
        {
            return false;
        }
    }

    return true;
}

#ifdef _WIN32
bool ContainsBlacklistedName(const std::wstring& lowerText)
{
    static constexpr const wchar_t* kBlacklist[] = {
        L"cheat engine", L"cheatengine", L"x64dbg",       L"x32dbg",      L"ollydbg",        L"wpe pro",
        L"wpepro",       L"hastymu",     L"muproxy",      L"mu proxy",    L"process hacker", L"processhacker",
        L"artmoney",     L"hithack",     L"speedhack",    L"cpoint",      L"cpotion",        L"xpotion",
        L"mupot",        L"autoqwe",     L"qweclicker",   L"autoclicker", L"auto clicker",   L"auto-clicker",
        L"autopot",      L"auto pot",    L"auto-pot",     L"autohotkey",  L"combobot",       L"combo bot",
        L"muclicker",    L"mu clicker",  L"eliteclicker", L"tinytask",    L"macro recorder", L"clickermann",
        L"fastclicker",  L"pulover",     L"jitbit",       L"keyran",      L"botmek",
    };

    for (const wchar_t* sig : kBlacklist)
    {
        if (lowerText.find(sig) != std::wstring::npos)
        {
            return true;
        }
    }
    return false;
}

std::wstring ToLowerCopy(const wchar_t* text)
{
    std::wstring s(text);
    for (wchar_t& ch : s)
    {
        if (ch >= L'A' && ch <= L'Z')
        {
            ch = static_cast<wchar_t>(ch + (L'a' - L'A'));
        }
    }
    return s;
}

BOOL CALLBACK EnumWindowsCheckProc(HWND hwnd, LPARAM lParam)
{
    if (!IsWindowVisible(hwnd))
    {
        return TRUE;
    }

    wchar_t title[256]{};
    const int len = GetWindowTextW(hwnd, title, 255);
    if (len > 0 && ContainsBlacklistedName(ToLowerCopy(title)))
    {
        *reinterpret_cast<bool*>(lParam) = true;
        return FALSE;
    }
    return TRUE;
}

uint8_t RunPlatformSecurityScan(uint64_t& prevTickMs, uint64_t& prevWallMs, int& clockStrikes)
{
    if (IsDebuggerPresent())
    {
        return 2;
    }

    BOOL remoteDebugger = FALSE;
    if (CheckRemoteDebuggerPresent(GetCurrentProcess(), &remoteDebugger) && remoteDebugger)
    {
        return 2;
    }

    const uint64_t nowTickMs = GetTickCount64();
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER uli{};
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    const uint64_t nowWallMs = uli.QuadPart / 10000ULL;

    if (prevWallMs != 0 && nowWallMs > prevWallMs && nowTickMs >= prevTickMs)
    {
        const uint64_t dtWall = nowWallMs - prevWallMs;
        const uint64_t dtTick = nowTickMs - prevTickMs;
        if (dtWall >= 3500 && dtWall <= 20000)
        {
            if (dtTick > (dtWall * 145ULL) / 100ULL || dtTick < (dtWall * 55ULL) / 100ULL)
            {
                if (++clockStrikes >= 3)
                {
                    return 3;
                }
            }
            else
            {
                clockStrikes = 0;
            }
        }
        else
        {
            clockStrikes = 0;
        }
    }
    prevTickMs = nowTickMs;
    prevWallMs = nowWallMs;

    bool foundWindow = false;
    EnumWindows(EnumWindowsCheckProc, reinterpret_cast<LPARAM>(&foundWindow));
    if (foundWindow)
    {
        return 1;
    }

    const DWORD selfPid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE)
    {
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(snap, &pe))
        {
            do
            {
                if (pe.th32ProcessID != selfPid && ContainsBlacklistedName(ToLowerCopy(pe.szExeFile)))
                {
                    CloseHandle(snap);
                    return 1;
                }
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }

    return 0;
}

void ShowCheatTerminationNotice(uint8_t reason)
{
    const char* msg = "[TR] Yasakli arac veya mudahale tespit edildi. Oyun kapatiliyor.\n"
                      "[EN] Forbidden tool or tampering detected. Closing game.\n"
                      "[RU] Обнаружена запрещенная программа. Игра закрывается.\n"
                      "[ES] Herramienta prohibida detectada. Cerrando el juego.\n"
                      "[PT] Ferramenta proibida detectada. Fechando o jogo.";

    if (reason == 2)
    {
        msg = "[TR] Debugger tespit edildi. Oyun kapatiliyor.\n"
              "[EN] Debugger detected. Closing game.\n"
              "[RU] Обнаружен отладчик. Игра закрывается.\n"
              "[ES] Depurador detectado. Cerrando el juego.\n"
              "[PT] Depurador detectado. Fechando o jogo.";
    }
    else if (reason == 3)
    {
        msg = "[TR] Zaman / Hiz hilesi tespit edildi. Oyun kapatiliyor.\n"
              "[EN] Speed / Clock manipulation detected. Closing game.\n"
              "[RU] Обнаружен спидхак (ускорение времени). Игра закрывается.\n"
              "[ES] Manipulacion de velocidad detectada. Cerrando el juego.\n"
              "[PT] Manipulacao de velocidade detectada. Fechando o jogo.";
    }
    else if (reason == 4)
    {
        msg = "[TR] Oyun dosyalari eksik veya bozuk. Launcher ile onarin.\n"
              "[EN] Game files missing or corrupted. Repair via Launcher.\n"
              "[RU] Файлы игры повреждены или отсутствуют. Запустите Launcher.\n"
              "[ES] Archivos del juego danados. Repare con el Launcher.\n"
              "[PT] Arquivos do jogo corrompidos. Repare pelo Launcher.";
    }

    Core::Platform::ShowFatalError(std::string("VeyloraGuard"), std::string(msg));
}
#else
uint8_t RunPlatformSecurityScan(uint64_t&, uint64_t&, int&)
{
    return 0;
}

void ShowCheatTerminationNotice(uint8_t reason)
{
    (void)reason;
    Core::Platform::RequestQuit();
}
#endif

void GuardWorkerLoop()
{
    uint64_t prevTickMs = 0;
    uint64_t prevWallMs = 0;
    int clockStrikes = 0;

    while (!g_stopping.load(std::memory_order_acquire))
    {
        if (!CheckCriticalDataFiles())
        {
            g_filesOk.store(false, std::memory_order_release);
        }

        const uint8_t reason = RunPlatformSecurityScan(prevTickMs, prevWallMs, clockStrikes);
        if (reason != 0)
        {
            g_detectedReason.store(reason, std::memory_order_release);
            break;
        }

        std::unique_lock<std::mutex> lock(g_guardMutex);
        g_guardCv.wait_for(lock, std::chrono::milliseconds(kScanIntervalMs),
                           [] { return g_stopping.load(std::memory_order_acquire); });
    }
}
} // namespace

void VeyloraGuard::Initialize()
{
    EnsureHwidComputed();
    if (g_initialized.exchange(true))
    {
        return;
    }

    g_filesOk.store(CheckCriticalDataFiles(), std::memory_order_release);
    g_stopping.store(false, std::memory_order_release);
    g_detectedReason.store(0, std::memory_order_release);
    g_cheatActionTriggered = false;
    g_lastHeartbeatMs = 0;
    g_guardThread = std::thread(GuardWorkerLoop);
}

void VeyloraGuard::Shutdown()
{
    if (!g_initialized.exchange(false))
    {
        return;
    }

    g_stopping.store(true, std::memory_order_release);
    g_guardCv.notify_all();
    if (g_guardThread.joinable())
    {
        g_guardThread.join();
    }
}

void VeyloraGuard::BuildLoginSerial(BYTE outSerial[16])
{
    EnsureHwidComputed();
    std::memcpy(outSerial, kSerialMagic.data(), 4);
    std::memcpy(outSerial + 4, g_hwidBytes12.data(), 12);
}

uint32_t VeyloraGuard::ComputeHeartbeatToken()
{
    EnsureHwidComputed();
    const uint8_t counter = static_cast<uint8_t>(g_heartbeatCounter.fetch_add(1, std::memory_order_relaxed) & 0x7Fu);
    const uint8_t meta = static_cast<uint8_t>(counter | (g_filesOk.load(std::memory_order_acquire) ? 0x80u : 0x00u));
    return ComputeTokenForMeta(g_hwidBytes12.data(), meta);
}

void VeyloraGuard::Tick()
{
    if (!g_initialized.load(std::memory_order_acquire))
    {
        return;
    }

    const uint8_t detected = g_detectedReason.load(std::memory_order_acquire);
    if (detected != 0 && !g_cheatActionTriggered)
    {
        g_cheatActionTriggered = true;
        if (SocketClient != nullptr && SocketClient->State() == Network::ConnectionState::Open &&
            SocketClient->ToGameServer() != nullptr)
        {
            SocketClient->ToGameServer()->SendLogOutByCheatDetection(detected, 4);
        }
        ShowCheatTerminationNotice(detected);
        return;
    }

    if (!g_bGameServerConnected || SocketClient == nullptr || SocketClient->State() != Network::ConnectionState::Open ||
        SocketClient->ToGameServer() == nullptr)
    {
        g_lastHeartbeatMs = 0;
        return;
    }

    const uint64_t nowMs = NowMonotonicMs();
    if (g_lastHeartbeatMs == 0 || (nowMs - g_lastHeartbeatMs) >= kHeartbeatIntervalMs)
    {
        g_lastHeartbeatMs = nowMs;
        SocketClient->ToGameServer()->SendChecksumResponse(ComputeHeartbeatToken());
    }
}
