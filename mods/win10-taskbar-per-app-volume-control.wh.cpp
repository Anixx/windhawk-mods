// ==WindhawkMod==
// @id              win10-taskbar-per-app-volume-control
// @name            Win10 Taskbar Per-App Volume Control
// @description     Adjust per-app volume by scrolling the mouse wheel over Win10 taskbar buttons
// @version         1.0.2
// @author          Anixx
// @github 			https://github.com/Anixx
// @include         explorer.exe
// @compilerOptions -lole32 -loleaut32 -lcomctl32 -loleacc
// ==/WindhawkMod==

// ==WindhawkModReadme==
/*
# Taskbar Volume Control

**!Important!** This mod works with the Windows 10 taskbar running either under Windows 10 or Windows 11.
For Windows 11 taskbar, use this mod: [Taskbar Volume Control Per-App](https://windhawk.net/mods/taskbar-volume-control-per-app).

Scroll the mouse wheel over an application's taskbar button to adjust its
volume. A tooltip follows your cursor showing the current volume level.

- **Scroll Up**: Increase volume
- **Scroll Down**: Decrease volume
- Only affects apps that have an active audio session
*/
// ==/WindhawkModReadme==

// ==WindhawkModSettings==
/*
- volumeStep: 2
  $name: Volume Step (%)
  $description: How much to change volume per scroll tick (1-20)
*/
// ==/WindhawkModSettings==


#include <atomic>
#include <windowsx.h>
#include <commctrl.h>
#include <oleacc.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <tlhelp32.h>
#include <vector>
#include <unordered_set>

struct {
    std::atomic_int volumeStep;
} g_settings;

// One private UI thread per Explorer process, started only by the first real
// volume change. No timer callback is ever queued on the Explorer thread.
static std::atomic_bool g_initialized{false};
static WCHAR g_volumeLabel[64] = L"Volume";
static constexpr DWORD kTipLifetime = 1500;
struct Request {
    ULONGLONG serial = 0;
    ULONGLONG until = 0;
    POINT pt{};
    int percent = 0;
};
static SRWLOCK g_tipLock = SRWLOCK_INIT;
static HANDLE g_wake = nullptr;
static HANDLE g_thread = nullptr;
static Request g_latest;
static bool g_stopping = false;

struct Tip {
    HWND wnd = nullptr;
    WCHAR text[128]{};
    TTTOOLINFOW tool{};

    void reset() {
        if (!wnd) return;
        if (GetWindowThreadProcessId(wnd, nullptr) == GetCurrentThreadId()) {
            SendMessageW(wnd, TTM_TRACKACTIVATE, FALSE, (LPARAM)&tool);
            SendMessageW(wnd, TTM_POP, 0, 0);
            ShowWindow(wnd, SW_HIDE);
            DestroyWindow(wnd);
        }
        wnd = nullptr;
    }
    void show(const Request& r) {
        if (wnd && GetWindowThreadProcessId(wnd, nullptr) != GetCurrentThreadId())
            wnd = nullptr;
        if (!wnd) {
            wnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE,
                TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
                CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
                nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
            if (!wnd) return;
            tool = {};
            tool.cbSize = TTTOOLINFOW_V2_SIZE;
            tool.uFlags = TTF_TRACK | TTF_ABSOLUTE;
            tool.uId = 1;
            tool.lpszText = text;
            if (!SendMessageW(wnd, TTM_ADDTOOLW, 0, (LPARAM)&tool)) {
                reset();
                return;
            }
        }
        wsprintfW(text, L"%s: %d%%", g_volumeLabel, r.percent);
        SendMessageW(wnd, TTM_UPDATETIPTEXTW, 0, (LPARAM)&tool);
        SendMessageW(wnd, TTM_TRACKPOSITION, 0,
                     MAKELPARAM(r.pt.x + 16, r.pt.y - 40));
        SendMessageW(wnd, TTM_TRACKACTIVATE, TRUE, (LPARAM)&tool);
    }
};

static DWORD WINAPI TipThread(void*) {
    Tip tip{};
    ULONGLONG seen = 0;
    for (;;) {
        AcquireSRWLockShared(&g_tipLock);
        const Request r = g_latest;
        const bool stopping = g_stopping;
        ReleaseSRWLockShared(&g_tipLock);
        if (stopping) break;
        // Use the deadline of the last scroll, not the time at which a busy
        // thread first had a chance to draw. Never replay expired requests.
        if (seen != r.serial) {
            seen = r.serial;
            if (GetTickCount64() < r.until) tip.show(r);
        }
        const auto now = GetTickCount64();
        if (now >= r.until) tip.reset();
        const DWORD timeout = tip.wnd ? DWORD(r.until - now) : INFINITE;
        DWORD wait = MsgWaitForMultipleObjectsEx(1, &g_wake, timeout,
                                                  QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (wait == WAIT_FAILED) break;
        if (wait == WAIT_OBJECT_0 + 1) {
            // Bound each batch so even a flood of messages cannot defer expiry.
            MSG msg;
            for (int i = 0; i < 32 && PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE); ++i) {
                if (msg.message == WM_QUIT) {
                    tip.reset();
                    return 0;
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
    }
    tip.reset();
    return 0;
}

static void ShowVolumeTooltip(int volumePercent, POINT pt) {
    AcquireSRWLockExclusive(&g_tipLock);
    if (!g_stopping && g_initialized.load()) {
        if (g_thread && WaitForSingleObject(g_thread, 0) == WAIT_OBJECT_0) {
            CloseHandle(g_thread);
            g_thread = nullptr;
        }
        if (!g_wake) g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (g_wake && !g_thread)
            g_thread = CreateThread(nullptr, 0, TipThread, nullptr, 0, nullptr);
        if (g_thread) {
            g_latest = {g_latest.serial + 1, GetTickCount64() + kTipLifetime,
                        pt, volumePercent};
            SetEvent(g_wake);
        }
    }
    ReleaseSRWLockExclusive(&g_tipLock);
}

static void StopTipThread() {
    AcquireSRWLockExclusive(&g_tipLock);
    g_stopping = true;
    HANDLE thread = g_thread;
    if (g_wake) SetEvent(g_wake);
    ReleaseSRWLockExclusive(&g_tipLock);
    if (thread) {
        WaitForSingleObject(thread, INFINITE);
        CloseHandle(thread);
    }
    if (g_wake) CloseHandle(g_wake);
    g_thread = nullptr;
    g_wake = nullptr;
}

// ─── Process tree ───────────────────────────────────────────────

static std::unordered_set<DWORD> GetProcessTree(DWORD rootPid) {
    std::unordered_set<DWORD> pids;
    pids.insert(rootPid);

    std::vector<std::pair<DWORD, DWORD>> procList;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(snap, &pe)) {
            do {
                procList.push_back({ pe.th32ProcessID, pe.th32ParentProcessID });
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (auto& p : procList) {
            if (pids.count(p.second) && !pids.count(p.first)) {
                pids.insert(p.first);
                changed = true;
            }
        }
    }
    return pids;
}

// ─── Audio volume ───────────────────────────────────────────────

static bool AdjustProcessVolume(DWORD targetPid, float newVolume, float* outVolume) {
    auto pids = GetProcessTree(targetPid);
    bool found = false;

    IMMDeviceEnumerator* pEnum = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
                                  CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                  (void**)&pEnum);
    if (FAILED(hr) || !pEnum) return false;

    IMMDevice* pDevice = nullptr;
    hr = pEnum->GetDefaultAudioEndpoint(eRender, eMultimedia, &pDevice);
    if (FAILED(hr) || !pDevice) { pEnum->Release(); return false; }

    IAudioSessionManager2* pMgr = nullptr;
    hr = pDevice->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL,
                           nullptr, (void**)&pMgr);
    if (FAILED(hr) || !pMgr) { pDevice->Release(); pEnum->Release(); return false; }

    IAudioSessionEnumerator* pSessions = nullptr;
    hr = pMgr->GetSessionEnumerator(&pSessions);
    if (FAILED(hr) || !pSessions) {
        pMgr->Release(); pDevice->Release(); pEnum->Release(); return false;
    }

    int count = 0;
    pSessions->GetCount(&count);

    for (int i = 0; i < count; i++) {
        IAudioSessionControl* pCtl = nullptr;
        if (FAILED(pSessions->GetSession(i, &pCtl)) || !pCtl) continue;

        IAudioSessionControl2* pCtl2 = nullptr;
        if (SUCCEEDED(pCtl->QueryInterface(__uuidof(IAudioSessionControl2),
                                           (void**)&pCtl2)) && pCtl2) {
            DWORD sessionPid = 0;
            if (SUCCEEDED(pCtl2->GetProcessId(&sessionPid)) && pids.count(sessionPid)) {
                ISimpleAudioVolume* pVol = nullptr;
                if (SUCCEEDED(pCtl2->QueryInterface(__uuidof(ISimpleAudioVolume),
                                                    (void**)&pVol)) && pVol) {
                    if (newVolume >= 0.0f) {
                        pVol->SetMasterVolume(
                            (std::max)(0.0f, (std::min)(1.0f, newVolume)), nullptr);
                    }
                    float vol = 0.0f;
                    pVol->GetMasterVolume(&vol);
                    if (outVolume) *outVolume = vol;
                    found = true;
                    pVol->Release();
                }
            }
            pCtl2->Release();
        }
        pCtl->Release();
        if (found) break;
    }

    pSessions->Release();
    pMgr->Release();
    pDevice->Release();
    pEnum->Release();
    return found;
}

// ─── Get PID from taskbar button ────────────────────────────────

struct WindowFindCtx {
    const WCHAR* name;
    size_t nameLen;
    DWORD bestPid;
    size_t bestMatchLen;
};

static BOOL CALLBACK EnumWindowsFindProc(HWND hwnd, LPARAM lp) {
    WindowFindCtx* c = (WindowFindCtx*)lp;
    if (!IsWindowVisible(hwnd)) return TRUE;

    LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (exStyle & WS_EX_TOOLWINDOW) return TRUE;
    HWND owner = GetWindow(hwnd, GW_OWNER);
    if (owner && !(exStyle & WS_EX_APPWINDOW)) return TRUE;

    WCHAR title[512];
    int len = GetWindowTextW(hwnd, title, 512);
    if (len == 0) return TRUE;

    std::wstring accName(c->name, c->nameLen);
    std::wstring wTitle(title, len);

    size_t matchLen = 0;
    bool match = false;

    if (accName == wTitle) {
        match = true;
        matchLen = wTitle.length() * 2;
    } else if (accName.find(wTitle) != std::wstring::npos) {
        match = true;
        matchLen = wTitle.length();
    } else if (wTitle.find(accName) != std::wstring::npos) {
        match = true;
        matchLen = accName.length();
    }

    if (match && matchLen > c->bestMatchLen) {
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        c->bestPid = pid;
        c->bestMatchLen = matchLen;
    }
    return TRUE;
}

static DWORD GetPidFromTaskbarPoint(POINT screenPt) {
    IAccessible* pAcc = nullptr;
    VARIANT varChild;
    VariantInit(&varChild);

    HRESULT hr = AccessibleObjectFromPoint(screenPt, &pAcc, &varChild);
    if (FAILED(hr) || !pAcc) return 0;

    VARIANT varRole;
    VariantInit(&varRole);
    hr = pAcc->get_accRole(varChild, &varRole);
    bool isButton = false;
    if (SUCCEEDED(hr) && varRole.vt == VT_I4) {
        isButton = (varRole.lVal == ROLE_SYSTEM_PUSHBUTTON ||
                    varRole.lVal == ROLE_SYSTEM_LISTITEM ||
                    varRole.lVal == ROLE_SYSTEM_BUTTONMENU);
    }
    VariantClear(&varRole);

    if (!isButton) {
        VariantClear(&varChild);
        pAcc->Release();
        return 0;
    }

    BSTR bstrName = nullptr;
    hr = pAcc->get_accName(varChild, &bstrName);
    VariantClear(&varChild);
    pAcc->Release();

    if (FAILED(hr) || !bstrName) return 0;

    size_t nameLen = SysStringLen(bstrName);
    if (nameLen == 0) { SysFreeString(bstrName); return 0; }

    WindowFindCtx ctx;
    ctx.name = bstrName;
    ctx.nameLen = nameLen;
    ctx.bestPid = 0;
    ctx.bestMatchLen = 0;
    EnumWindows(EnumWindowsFindProc, (LPARAM)&ctx);

    SysFreeString(bstrName);
    return ctx.bestPid;
}

// ─── Point over task list check ─────────────────────────────────

static bool IsPointOverTaskList(POINT screenPt) {
    HWND hwnd = WindowFromPoint(screenPt);
    while (hwnd) {
        WCHAR cls[256];
        GetClassNameW(hwnd, cls, 256);
        if (wcscmp(cls, L"MSTaskListWClass") == 0)
            return true;
        hwnd = GetParent(hwnd);
    }
    return false;
}

// ─── Hook DispatchMessageW ──────────────────────────────────────

using DispatchMessageW_t = LRESULT(WINAPI*)(const MSG*);
DispatchMessageW_t g_origDispatchMessageW = nullptr;

LRESULT WINAPI HookedDispatchMessageW(const MSG* lpMsg) {
    if (g_initialized && lpMsg && lpMsg->message == WM_MOUSEWHEEL) {
        POINT pt;
        pt.x = GET_X_LPARAM(lpMsg->lParam);
        pt.y = GET_Y_LPARAM(lpMsg->lParam);

        if (IsPointOverTaskList(pt)) {
            short delta = GET_WHEEL_DELTA_WPARAM(lpMsg->wParam);
            DWORD pid = GetPidFromTaskbarPoint(pt);
            if (pid) {
                float step = (float)g_settings.volumeStep.load() / 100.0f;
                float currentVol = -1.0f;
                AdjustProcessVolume(pid, -1.0f, &currentVol);

                if (currentVol >= 0.0f) {
                    float newVol = currentVol + (delta > 0 ? step : -step);
                    newVol = (std::max)(0.0f, (std::min)(1.0f, newVol));
                    float resultVol = 0.0f;
                    if (AdjustProcessVolume(pid, newVol, &resultVol)) {
                        int pct = (int)(resultVol * 100.0f + 0.5f);
                        ShowVolumeTooltip(pct, pt);
                        return 0;
                    }
                }
            }
        }
    }
    return g_origDispatchMessageW(lpMsg);
}

// ─── Settings ───────────────────────────────────────────────────

static void LoadSettings() {
    int step = Wh_GetIntSetting(L"volumeStep");
    g_settings.volumeStep.store((std::max)(1, (std::min)(20, step)));
}

static void LoadVolumeLabel() {
    HMODULE hShell32 = LoadLibraryW(L"shell32.dll");
    if (hShell32) {
        int len = LoadStringW(hShell32, 22066, g_volumeLabel,
                              sizeof(g_volumeLabel) / sizeof(g_volumeLabel[0]));
        if (len == 0) {
            wcscpy(g_volumeLabel, L"Volume");
        }
        FreeLibrary(hShell32);
    }
}

// ─── Mod lifecycle ──────────────────────────────────────────────

BOOL Wh_ModInit() {
    g_stopping = false;
    g_latest = {};
    LoadSettings();
    LoadVolumeLabel();

    Wh_SetFunctionHook((void*)DispatchMessageW,
                        (void*)HookedDispatchMessageW,
                        (void**)&g_origDispatchMessageW);

    g_initialized = true;
    return TRUE;
}

void Wh_ModBeforeUninit() {
    g_initialized.store(false);
}

void Wh_ModUninit() {
    g_initialized.store(false);
    StopTipThread();
}

void Wh_ModSettingsChanged() {
    LoadSettings();
}
