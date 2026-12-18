// ==WindhawkMod==
// @id              smart-taskbar-autohide
// @name            Smart Taskbar Auto-Hide
// @description     Oculta automáticamente la barra de tareas solo cuando hay una ventana maximizada o en pantalla completa, manteniéndola fija en el escritorio y con ventanas flotantes.
// @version         1.0.0
// @author          Javier
// @include         explorer.exe
// @architecture    x86-64
// @compilerOptions -ldwmapi -luser32 -lshell32
// ==/WindhawkMod==

// ==WindhawkModReadme==
/*
# Smart Taskbar Auto-Hide

Hace que la barra de tareas de Windows 10 y Windows 11 sea inteligente:

- **Visible y fija por defecto:** En el escritorio vacío o con ventanas normales/flotantes, la barra de tareas permanece siempre visible.
- **Ocultado automático al maximizar:** Cuando existe al menos una ventana visible maximizada o en pantalla completa, la barra de tareas se oculta automáticamente.
- **Acceso rápido con el ratón:** Al acercar el cursor al borde donde se encuentra la barra de tareas, reaparece temporalmente y vuelve a ocultarse al retirar el ratón.
- **Restauración inmediata y segura:** Al minimizar, restaurar o cerrar la ventana maximizada (o al desactivar el mod), la barra vuelve a su estado visible original.

## Modos multimonitor
- **Todos los monitores (Auto-Hide nativo):** Utiliza `SHAppBarMessage` (`ABS_AUTOHIDE`). Las ventanas maximizadas aprovechan el 100 % del alto de la pantalla con la animación nativa de Windows 10/11.
- **Solo el monitor con ventana maximizada:** Oculta de forma independiente únicamente la barra de tareas del monitor que tiene una ventana maximizada, usando la sensibilidad en píxeles configurada para mostrarla al pasar el ratón.
*/
// ==/WindhawkModReadme==

// ==WindhawkModSettings==
/*
- hideDelayMs: 300
  $name: Retardo de ocultado (ms)
  $description: Tiempo en milisegundos antes de ocultar la barra de tareas tras maximizar una ventana o retirar el ratón.
- showDelayMs: 100
  $name: Retardo de mostrado (ms)
  $description: Tiempo en milisegundos antes de mostrar la barra de tareas al acercar el ratón al borde o restaurar ventanas.
- hoverSensitivityPx: 4
  $name: Sensibilidad del borde (px)
  $description: Distancia en píxeles desde el borde de la pantalla donde el ratón activa la barra oculta en modo por monitor (1 a 50).
- multiMonitorMode: allMonitors
  $name: Modo multimonitor
  $description: Elige si usar auto-hide nativo en todos los monitores o ocultar solo la barra del monitor con una ventana maximizada.
  $options:
  - allMonitors: Todos los monitores (Auto-Hide nativo de Windows)
  - activeMonitorOnly: Solo el monitor con ventana maximizada (por monitor)
- excludedProcesses:
  - ""
  $name: Procesos excluidos
  $description: Nombres de ejecutables (por ejemplo, "obs64.exe" o "vlc.exe") que no ocultarán la barra de tareas al maximizarse.
*/
// ==/WindhawkModSettings==

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <shellapi.h>
#include <dwmapi.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cwchar>
#include <cwctype>
#include <iterator>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

// ============================================================================
// Constantes de mensajes internos y temporizadores
// ============================================================================

constexpr wchar_t kMsgWindowClass[] = L"WindhawkSmartTaskbarMsgWnd";

constexpr UINT WM_APP_SETTINGS_CHANGED = WM_APP + 1;
constexpr UINT WM_APP_EVALUATE_NOW     = WM_APP + 2;

constexpr UINT_PTR TIMER_DEBOUNCE_EVAL = 1;
constexpr UINT_PTR TIMER_BACKUP_POLL   = 2;
constexpr UINT_PTR TIMER_HOVER_CHECK   = 3;
constexpr UINT_PTR TIMER_DELAY_COMMIT  = 4;

constexpr UINT kDebounceEvalMs = 50;
constexpr UINT kBackupPollMs   = 400;
constexpr UINT kHoverCheckMs   = 60;
constexpr int  kHoverExitMarginPx = 12;

// ============================================================================
// Configuración del mod
// ============================================================================

enum class MultiMonitorMode {
    AllMonitors,
    ActiveMonitorOnly,
};

struct ModSettings {
    int hideDelayMs = 300;
    int showDelayMs = 100;
    int hoverSensitivityPx = 4;
    MultiMonitorMode multiMonitorMode = MultiMonitorMode::AllMonitors;
    std::unordered_set<std::wstring> excludedProcesses;
};

SRWLOCK g_settingsLock = SRWLOCK_INIT;
ModSettings g_settings;

// ============================================================================
// Estado del hilo de trabajo y de las barras de tareas
// ============================================================================

HANDLE g_workerThread = nullptr;
DWORD g_workerThreadId = 0;
std::atomic<bool> g_stopRequested{false};
std::atomic<HWND> g_msgWnd{nullptr};
std::vector<HWINEVENTHOOK> g_winEventHooks;

struct MonitorTaskbarState {
    HMONITOR hMon = nullptr;
    HWND hTaskbar = nullptr;
    bool isPrimary = false;
    UINT edge = ABE_BOTTOM;
    RECT lastVisibleRect = {};
    bool hasValidRect = false;
    bool hiddenByMod = false;
    bool hoverRevealed = false;
    bool pendingWantHide = false;
    ULONGLONG pendingSinceTick = 0;
};

std::unordered_map<HMONITOR, MonitorTaskbarState> g_monitorStates;

// Estado para el modo global (SHAppBarMessage / ABS_AUTOHIDE)
bool g_savedOriginalAutoHide = false;
bool g_originalAutoHideEnabled = false;
bool g_currentModAutoHideEnabled = false;
bool g_globalPendingWantHide = false;
ULONGLONG g_globalPendingSinceTick = 0;
bool g_hoverTimerActive = false;

// ============================================================================
// Utilidades de cadenas y procesos
// ============================================================================

std::wstring ToLowerCopy(const std::wstring& input) {
    std::wstring result = input;
    std::transform(result.begin(), result.end(), result.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return result;
}

std::wstring GetProcessFileNameLower(DWORD pid) {
    if (pid == 0) {
        return L"";
    }

    HANDLE hProcess = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProcess) {
        return L"";
    }

    wchar_t buffer[MAX_PATH * 2];
    DWORD size = static_cast<DWORD>(std::size(buffer));
    std::wstring result;

    if (QueryFullProcessImageNameW(hProcess, 0, buffer, &size) && size > 0) {
        std::wstring fullPath(buffer, size);
        size_t slashPos = fullPath.find_last_of(L"\\/");
        result = (slashPos != std::wstring::npos) ? fullPath.substr(slashPos + 1) : fullPath;
        result = ToLowerCopy(result);
    }

    CloseHandle(hProcess);
    return result;
}

std::wstring GetWindowClassNameSafe(HWND hwnd) {
    wchar_t className[128] = {};
    int len = GetClassNameW(hwnd, className, static_cast<int>(std::size(className)));
    if (len <= 0) {
        return L"";
    }
    return std::wstring(className, len);
}

// ============================================================================
// Carga y lectura segura de ajustes de Windhawk
// ============================================================================

void LoadSettings() {
    ModSettings newSettings;

    newSettings.hideDelayMs = std::clamp(Wh_GetIntSetting(L"hideDelayMs"), 0, 5000);
    newSettings.showDelayMs = std::clamp(Wh_GetIntSetting(L"showDelayMs"), 0, 5000);
    newSettings.hoverSensitivityPx = std::clamp(Wh_GetIntSetting(L"hoverSensitivityPx"), 1, 50);

    PCWSTR modeStr = Wh_GetStringSetting(L"multiMonitorMode");
    if (modeStr && wcscmp(modeStr, L"activeMonitorOnly") == 0) {
        newSettings.multiMonitorMode = MultiMonitorMode::ActiveMonitorOnly;
    } else {
        newSettings.multiMonitorMode = MultiMonitorMode::AllMonitors;
    }
    Wh_FreeStringSetting(modeStr);

    // En Windhawk, los índices inexistentes devuelven cadena vacía (""), no nullptr.
    for (int i = 0;; i++) {
        PCWSTR proc = Wh_GetStringSetting(L"excludedProcesses[%d]", i);
        bool hasValue = proc && *proc != L'\0';
        if (hasValue) {
            newSettings.excludedProcesses.insert(ToLowerCopy(proc));
        }
        Wh_FreeStringSetting(proc);
        if (!hasValue) {
            break;
        }
    }

    AcquireSRWLockExclusive(&g_settingsLock);
    g_settings = std::move(newSettings);
    ReleaseSRWLockExclusive(&g_settingsLock);
}

ModSettings GetSettingsSnapshot() {
    AcquireSRWLockShared(&g_settingsLock);
    ModSettings copy = g_settings;
    ReleaseSRWLockShared(&g_settingsLock);
    return copy;
}

// ============================================================================
// Control nativo de Auto-Hide (SHAppBarMessage)
// ============================================================================

bool QueryNativeAutoHideState(HWND hPrimaryTray) {
    if (!hPrimaryTray || !IsWindow(hPrimaryTray)) {
        return false;
    }
    APPBARDATA abd = {};
    abd.cbSize = sizeof(APPBARDATA);
    abd.hWnd = hPrimaryTray;
    UINT_PTR state = SHAppBarMessage(ABM_GETSTATE, &abd);
    return (state & ABS_AUTOHIDE) != 0;
}

void ApplyNativeAutoHideState(HWND hPrimaryTray, bool enableAutoHide) {
    if (!hPrimaryTray || !IsWindow(hPrimaryTray)) {
        return;
    }

    if (!g_savedOriginalAutoHide) {
        g_originalAutoHideEnabled = QueryNativeAutoHideState(hPrimaryTray);
        g_currentModAutoHideEnabled = g_originalAutoHideEnabled;
        g_savedOriginalAutoHide = true;
    }

    // Evita llamadas redundantes a SHAppBarMessage que provocarían parpadeos.
    if (g_currentModAutoHideEnabled == enableAutoHide) {
        return;
    }

    APPBARDATA abd = {};
    abd.cbSize = sizeof(APPBARDATA);
    abd.hWnd = hPrimaryTray;
    abd.lParam = enableAutoHide ? ABS_AUTOHIDE : 0;
    SHAppBarMessage(ABM_SETSTATE, &abd);

    g_currentModAutoHideEnabled = enableAutoHide;
    Wh_Log(L"SmartTaskbar: Auto-Hide nativo -> %s", enableAutoHide ? L"ACTIVADO" : L"DESACTIVADO");
}

void RestoreNativeAutoHideIfModified() {
    if (!g_savedOriginalAutoHide) {
        return;
    }

    HWND hPrimaryTray = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (hPrimaryTray && IsWindow(hPrimaryTray) &&
        g_currentModAutoHideEnabled != g_originalAutoHideEnabled) {
        APPBARDATA abd = {};
        abd.cbSize = sizeof(APPBARDATA);
        abd.hWnd = hPrimaryTray;
        abd.lParam = g_originalAutoHideEnabled ? ABS_AUTOHIDE : 0;
        SHAppBarMessage(ABM_SETSTATE, &abd);
        g_currentModAutoHideEnabled = g_originalAutoHideEnabled;
    }

    g_savedOriginalAutoHide = false;
    g_globalPendingSinceTick = 0;
}

// ============================================================================
// Detección de interacción con el Shell (Inicio, Búsqueda, Bandeja del sistema)
// ============================================================================

bool IsShellFlyoutOrTaskbarFocused() {
    HWND hFg = GetForegroundWindow();
    if (!hFg || !IsWindow(hFg)) {
        return false;
    }

    std::wstring cls = GetWindowClassNameSafe(hFg);
    if (cls == L"Shell_TrayWnd" ||
        cls == L"Shell_SecondaryTrayWnd" ||
        cls == L"NotifyIconOverflowWindow" ||
        cls == L"TopLevelWindowForOverflowXamlIsland" ||
        cls == L"Windows.UI.Core.CoreWindow" ||
        cls == L"XamlExplorerHostIslandWindow") {
        return true;
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(hFg, &pid);
    std::wstring procName = GetProcessFileNameLower(pid);
    if (procName == L"startmenuexperiencehost.exe" ||
        procName == L"searchhost.exe" ||
        procName == L"searchapp.exe" ||
        procName == L"shellexperiencehost.exe") {
        return true;
    }

    return false;
}

// ============================================================================
// Filtrado y detección de ventanas maximizadas o en pantalla completa
// ============================================================================

bool IsIgnoredSystemClass(const std::wstring& cls) {
    static const std::unordered_set<std::wstring> kIgnoredClasses = {
        L"Progman",
        L"WorkerW",
        L"Shell_TrayWnd",
        L"Shell_SecondaryTrayWnd",
        L"NotifyIconOverflowWindow",
        L"TopLevelWindowForOverflowXamlIsland",
        L"Windows.UI.Core.CoreWindow",
        L"EdgeUiInputTopWndClass",
        L"ForegroundStaging",
        L"MultitaskingViewFrame",
        L"XamlExplorerHostIslandWindow",
        L"TaskListThumbnailWnd",
        L"tooltips_class32",
    };
    return kIgnoredClasses.find(cls) != kIgnoredClasses.end();
}

bool IsWindowCloaked(HWND hwnd) {
    DWORD cloaked = 0;
    HRESULT hr = DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    return SUCCEEDED(hr) && cloaked != 0;
}

RECT GetAccurateWindowRect(HWND hwnd) {
    RECT rc = {};
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) {
        GetWindowRect(hwnd, &rc);
    }
    return rc;
}

struct EnumWindowsContext {
    const ModSettings* settings = nullptr;
    std::unordered_set<HMONITOR> maximizedMonitors;
};

BOOL CALLBACK EnumMaximizedWindowsProc(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<EnumWindowsContext*>(lParam);
    if (!ctx || !hwnd) {
        return TRUE;
    }

    // 1. Debe ser visible y no estar minimizada.
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) {
        return TRUE;
    }

    // 2. Descartar ventanas ocultas por DWM (UWP suspendidas o de otros escritorios virtuales).
    if (IsWindowCloaked(hwnd)) {
        return TRUE;
    }

    // 3. Descartar estilos de ventanas auxiliares, tooltips y overlays transparentes.
    LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((exStyle & WS_EX_TOOLWINDOW) && !(exStyle & WS_EX_APPWINDOW)) {
        return TRUE;
    }
    if (exStyle & WS_EX_NOACTIVATE) {
        return TRUE;
    }
    if ((exStyle & WS_EX_TRANSPARENT) && (exStyle & WS_EX_LAYERED)) {
        return TRUE;
    }

    // 4. Descartar clases internas del escritorio y del Shell.
    std::wstring cls = GetWindowClassNameSafe(hwnd);
    if (cls.empty() || IsIgnoredSystemClass(cls)) {
        return TRUE;
    }

    // 5. Obtener monitor y validar dimensiones.
    HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL);
    if (!hMon) {
        return TRUE;
    }

    // Si ya sabemos que este monitor tiene una ventana maximizada, ahorrar trabajo.
    if (ctx->maximizedMonitors.find(hMon) != ctx->maximizedMonitors.end()) {
        return TRUE;
    }

    RECT rc = GetAccurateWindowRect(hwnd);
    if (rc.right <= rc.left || rc.bottom <= rc.top) {
        return TRUE;
    }

    MONITORINFO mi = {};
    mi.cbSize = sizeof(MONITORINFO);
    if (!GetMonitorInfoW(hMon, &mi)) {
        return TRUE;
    }

    // 6. Comprobar estado maximizado (IsZoomed) o pantalla completa sin bordes.
    bool isMaximized = IsZoomed(hwnd) != FALSE;
    constexpr int kTolerancePx = 2;
    bool isFullscreen =
        rc.left <= mi.rcMonitor.left + kTolerancePx &&
        rc.top <= mi.rcMonitor.top + kTolerancePx &&
        rc.right >= mi.rcMonitor.right - kTolerancePx &&
        rc.bottom >= mi.rcMonitor.bottom - kTolerancePx;

    if (!isMaximized && !isFullscreen) {
        return TRUE;
    }

    // 7. Comprobar si el proceso está en la lista de exclusiones del usuario.
    if (!ctx->settings->excludedProcesses.empty()) {
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        std::wstring procName = GetProcessFileNameLower(pid);
        if (!procName.empty() &&
            ctx->settings->excludedProcesses.find(procName) != ctx->settings->excludedProcesses.end()) {
            return TRUE;
        }
    }

    ctx->maximizedMonitors.insert(hMon);
    return TRUE;
}

// ============================================================================
// Descubrimiento y control por monitor (Shell_TrayWnd / Shell_SecondaryTrayWnd)
// ============================================================================

UINT DetectTaskbarEdgeFromRect(const RECT& taskbarRect, const RECT& monRect) {
    int width = taskbarRect.right - taskbarRect.left;
    int height = taskbarRect.bottom - taskbarRect.top;

    if (width >= height) {
        int distTop = std::abs(taskbarRect.top - monRect.top);
        int distBottom = std::abs(monRect.bottom - taskbarRect.bottom);
        return (distTop < distBottom) ? ABE_TOP : ABE_BOTTOM;
    } else {
        int distLeft = std::abs(taskbarRect.left - monRect.left);
        int distRight = std::abs(monRect.right - taskbarRect.right);
        return (distLeft < distRight) ? ABE_LEFT : ABE_RIGHT;
    }
}

void RegisterTaskbarWindow(HWND hTaskbar, bool isPrimary, std::unordered_set<HMONITOR>& seenMonitors) {
    if (!hTaskbar || !IsWindow(hTaskbar)) {
        return;
    }

    HMONITOR hMon = MonitorFromWindow(hTaskbar, MONITOR_DEFAULTTONEAREST);
    if (!hMon) {
        return;
    }

    seenMonitors.insert(hMon);
    auto& st = g_monitorStates[hMon];
    st.hMon = hMon;
    st.hTaskbar = hTaskbar;
    st.isPrimary = isPrimary;

    MONITORINFO mi = {};
    mi.cbSize = sizeof(MONITORINFO);
    bool hasMonInfo = GetMonitorInfoW(hMon, &mi) != FALSE;

    if (isPrimary) {
        APPBARDATA abd = {};
        abd.cbSize = sizeof(APPBARDATA);
        abd.hWnd = hTaskbar;
        if (SHAppBarMessage(ABM_GETTASKBARPOS, &abd)) {
            st.edge = abd.uEdge;
            if (abd.rc.right > abd.rc.left && abd.rc.bottom > abd.rc.top) {
                st.lastVisibleRect = abd.rc;
                st.hasValidRect = true;
            }
        }
    }

    if (IsWindowVisible(hTaskbar)) {
        RECT rc = {};
        if (GetWindowRect(hTaskbar, &rc) && rc.right > rc.left && rc.bottom > rc.top) {
            st.lastVisibleRect = rc;
            st.hasValidRect = true;
            if (hasMonInfo) {
                st.edge = DetectTaskbarEdgeFromRect(rc, mi.rcMonitor);
            }
        }
    }
}

void RefreshTaskbarWindows() {
    std::unordered_set<HMONITOR> seenMonitors;

    HWND hPrimary = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (hPrimary) {
        RegisterTaskbarWindow(hPrimary, true, seenMonitors);
    }

    HWND hSec = nullptr;
    while ((hSec = FindWindowExW(nullptr, hSec, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
        RegisterTaskbarWindow(hSec, false, seenMonitors);
    }

    // Limpiar monitores desconectados.
    for (auto it = g_monitorStates.begin(); it != g_monitorStates.end();) {
        if (seenMonitors.find(it->first) == seenMonitors.end()) {
            it = g_monitorStates.erase(it);
        } else {
            ++it;
        }
    }
}

bool IsCursorInEdgeTriggerZone(const MonitorTaskbarState& st, POINT pt, int sensitivityPx) {
    MONITORINFO mi = {};
    mi.cbSize = sizeof(MONITORINFO);
    if (!GetMonitorInfoW(st.hMon, &mi)) {
        return false;
    }

    const RECT& m = mi.rcMonitor;
    if (pt.x < m.left || pt.x >= m.right || pt.y < m.top || pt.y >= m.bottom) {
        return false;
    }

    switch (st.edge) {
        case ABE_TOP:
            return pt.y < m.top + sensitivityPx;
        case ABE_LEFT:
            return pt.x < m.left + sensitivityPx;
        case ABE_RIGHT:
            return pt.x >= m.right - sensitivityPx;
        case ABE_BOTTOM:
        default:
            return pt.y >= m.bottom - sensitivityPx;
    }
}

bool IsCursorNearRevealedTaskbar(const MonitorTaskbarState& st, POINT pt) {
    RECT rc = {};
    if (st.hTaskbar && IsWindow(st.hTaskbar) && IsWindowVisible(st.hTaskbar)) {
        GetWindowRect(st.hTaskbar, &rc);
    } else if (st.hasValidRect) {
        rc = st.lastVisibleRect;
    } else {
        return false;
    }

    rc.left   -= kHoverExitMarginPx;
    rc.top    -= kHoverExitMarginPx;
    rc.right  += kHoverExitMarginPx;
    rc.bottom += kHoverExitMarginPx;

    return PtInRect(&rc, pt) != FALSE;
}

void SetMonitorTaskbarHidden(MonitorTaskbarState& st, bool hide) {
    if (!st.hTaskbar || !IsWindow(st.hTaskbar)) {
        st.hiddenByMod = false;
        return;
    }

    if (hide && !st.hiddenByMod) {
        // Guardar el rectángulo visible antes de ocultar.
        RECT rc = {};
        if (GetWindowRect(st.hTaskbar, &rc) && rc.right > rc.left && rc.bottom > rc.top) {
            st.lastVisibleRect = rc;
            st.hasValidRect = true;
        }
        ShowWindowAsync(st.hTaskbar, SW_HIDE);
        st.hiddenByMod = true;
    } else if (!hide && st.hiddenByMod) {
        ShowWindowAsync(st.hTaskbar, SW_SHOWNOACTIVATE);
        st.hiddenByMod = false;
    }
}

void RestoreAllPerMonitorTaskbars() {
    for (auto& [hMon, st] : g_monitorStates) {
        if (st.hiddenByMod && st.hTaskbar && IsWindow(st.hTaskbar)) {
            ShowWindowAsync(st.hTaskbar, SW_SHOWNOACTIVATE);
        }
        st.hiddenByMod = false;
        st.hoverRevealed = false;
        st.pendingSinceTick = 0;
    }
}

void UpdateHoverTimerState(bool shouldRun) {
    HWND msgWnd = g_msgWnd.load(std::memory_order_acquire);
    if (!msgWnd) {
        return;
    }
    if (shouldRun && !g_hoverTimerActive) {
        SetTimer(msgWnd, TIMER_HOVER_CHECK, kHoverCheckMs, nullptr);
        g_hoverTimerActive = true;
    } else if (!shouldRun && g_hoverTimerActive) {
        KillTimer(msgWnd, TIMER_HOVER_CHECK);
        g_hoverTimerActive = false;
    }
}

void ScheduleDelayCommit(UINT delayMs) {
    HWND msgWnd = g_msgWnd.load(std::memory_order_acquire);
    if (!msgWnd) {
        return;
    }
    UINT clamped = std::max<UINT>(15, delayMs);
    SetTimer(msgWnd, TIMER_DELAY_COMMIT, clamped, nullptr);
}

// ============================================================================
// Lógica principal de evaluación de estado
// ============================================================================

void EvaluateTaskbarState() {
    ModSettings settings = GetSettingsSnapshot();
    ULONGLONG now = GetTickCount64();

    EnumWindowsContext ctx;
    ctx.settings = &settings;
    EnumWindows(EnumMaximizedWindowsProc, reinterpret_cast<LPARAM>(&ctx));

    bool shellFocused = IsShellFlyoutOrTaskbarFocused();

    // ------------------------------------------------------------------------
    // MODO 1: Todos los monitores (Auto-Hide nativo vía SHAppBarMessage)
    // ------------------------------------------------------------------------
    if (settings.multiMonitorMode == MultiMonitorMode::AllMonitors) {
        // Si veníamos del modo por monitor, restaurar barras ocultadas con SW_HIDE.
        RestoreAllPerMonitorTaskbars();
        UpdateHoverTimerState(false);

        HWND hPrimaryTray = FindWindowW(L"Shell_TrayWnd", nullptr);
        if (!hPrimaryTray || !IsWindow(hPrimaryTray)) {
            return;
        }

        // Si existe al menos una ventana maximizada/fullscreen en cualquier monitor,
        // activamos el comportamiento nativo de auto-hide (Windows gestiona el hover).
        bool wantAutoHide = !ctx.maximizedMonitors.empty();

        if (g_savedOriginalAutoHide && g_currentModAutoHideEnabled == wantAutoHide) {
            g_globalPendingSinceTick = 0;
            return;
        }

        int requiredDelay = wantAutoHide ? settings.hideDelayMs : settings.showDelayMs;
        if (requiredDelay <= 0) {
            ApplyNativeAutoHideState(hPrimaryTray, wantAutoHide);
            g_globalPendingSinceTick = 0;
            return;
        }

        if (g_globalPendingSinceTick == 0 || g_globalPendingWantHide != wantAutoHide) {
            g_globalPendingWantHide = wantAutoHide;
            g_globalPendingSinceTick = now;
            ScheduleDelayCommit(static_cast<UINT>(requiredDelay));
            return;
        }

        ULONGLONG elapsed = now - g_globalPendingSinceTick;
        if (elapsed >= static_cast<ULONGLONG>(requiredDelay)) {
            ApplyNativeAutoHideState(hPrimaryTray, wantAutoHide);
            g_globalPendingSinceTick = 0;
        } else {
            ScheduleDelayCommit(static_cast<UINT>(requiredDelay - elapsed));
        }
        return;
    }

    // ------------------------------------------------------------------------
    // MODO 2: Solo el monitor con ventana maximizada (control por monitor)
    // ------------------------------------------------------------------------
    RestoreNativeAutoHideIfModified();
    RefreshTaskbarWindows();

    POINT cursorPos = {};
    bool hasCursor = GetCursorPos(&cursorPos) != FALSE;

    bool anyMonitorNeedsHoverWatch = false;
    UINT minRemainingDelayMs = 0;

    for (auto& [hMon, st] : g_monitorStates) {
        bool hasMaxOnMonitor = ctx.maximizedMonitors.find(hMon) != ctx.maximizedMonitors.end();

        if (!hasMaxOnMonitor) {
            // No hay ventana maximizada en este monitor -> barra siempre visible.
            st.hoverRevealed = false;
            if (!st.hiddenByMod) {
                st.pendingSinceTick = 0;
                continue;
            }

            int delay = settings.showDelayMs;
            if (delay <= 0) {
                SetMonitorTaskbarHidden(st, false);
                st.pendingSinceTick = 0;
            } else {
                if (st.pendingSinceTick == 0 || st.pendingWantHide != false) {
                    st.pendingWantHide = false;
                    st.pendingSinceTick = now;
                    UINT rem = static_cast<UINT>(delay);
                    minRemainingDelayMs = (minRemainingDelayMs == 0) ? rem : std::min(minRemainingDelayMs, rem);
                } else {
                    ULONGLONG elapsed = now - st.pendingSinceTick;
                    if (elapsed >= static_cast<ULONGLONG>(delay)) {
                        SetMonitorTaskbarHidden(st, false);
                        st.pendingSinceTick = 0;
                    } else {
                        UINT rem = static_cast<UINT>(delay - elapsed);
                        minRemainingDelayMs = (minRemainingDelayMs == 0) ? rem : std::min(minRemainingDelayMs, rem);
                    }
                }
            }
            continue;
        }

        // Hay una ventana maximizada en este monitor -> vigilar ratón en el borde.
        anyMonitorNeedsHoverWatch = true;

        bool cursorRequestsShow = false;
        if (shellFocused) {
            cursorRequestsShow = true;
        } else if (hasCursor) {
            if (st.hiddenByMod) {
                if (IsCursorInEdgeTriggerZone(st, cursorPos, settings.hoverSensitivityPx)) {
                    cursorRequestsShow = true;
                }
            } else if (st.hoverRevealed) {
                if (IsCursorNearRevealedTaskbar(st, cursorPos) ||
                    IsCursorInEdgeTriggerZone(st, cursorPos, settings.hoverSensitivityPx)) {
                    cursorRequestsShow = true;
                }
            }
        }

        bool wantHide = !cursorRequestsShow;

        if (!wantHide) {
            st.hoverRevealed = true;
        }

        if (st.hiddenByMod == wantHide) {
            st.pendingSinceTick = 0;
            if (st.hiddenByMod) {
                st.hoverRevealed = false;
            }
            continue;
        }

        int delay = wantHide ? settings.hideDelayMs : settings.showDelayMs;
        if (delay <= 0) {
            SetMonitorTaskbarHidden(st, wantHide);
            if (wantHide) {
                st.hoverRevealed = false;
            }
            st.pendingSinceTick = 0;
        } else {
            if (st.pendingSinceTick == 0 || st.pendingWantHide != wantHide) {
                st.pendingWantHide = wantHide;
                st.pendingSinceTick = now;
                UINT rem = static_cast<UINT>(delay);
                minRemainingDelayMs = (minRemainingDelayMs == 0) ? rem : std::min(minRemainingDelayMs, rem);
            } else {
                ULONGLONG elapsed = now - st.pendingSinceTick;
                if (elapsed >= static_cast<ULONGLONG>(delay)) {
                    SetMonitorTaskbarHidden(st, wantHide);
                    if (wantHide) {
                        st.hoverRevealed = false;
                    }
                    st.pendingSinceTick = 0;
                } else {
                    UINT rem = static_cast<UINT>(delay - elapsed);
                    minRemainingDelayMs = (minRemainingDelayMs == 0) ? rem : std::min(minRemainingDelayMs, rem);
                }
            }
        }
    }

    if (minRemainingDelayMs > 0) {
        ScheduleDelayCommit(minRemainingDelayMs);
    }

    UpdateHoverTimerState(anyMonitorNeedsHoverWatch);
}

// ============================================================================
// Callback de WinEventHook y ventana de mensajes del hilo de trabajo
// ============================================================================

void CALLBACK WinEventProc(HWINEVENTHOOK /*hWinEventHook*/,
                           DWORD /*event*/,
                           HWND hwnd,
                           LONG idObject,
                           LONG idChild,
                           DWORD /*idEventThread*/,
                           DWORD /*dwmsEventTime*/) {
    HWND msgWnd = g_msgWnd.load(std::memory_order_acquire);
    // Filtrar estrictamente eventos de ventanas top-level para evitar ruido de CPU.
    if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF || !hwnd || !msgWnd) {
        return;
    }

    // Agrupar ráfagas de eventos con un debounce ligero de 50 ms.
    SetTimer(msgWnd, TIMER_DEBOUNCE_EVAL, kDebounceEvalMs, nullptr);
}

LRESULT CALLBACK MsgWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_TIMER:
            if (wParam == TIMER_DEBOUNCE_EVAL) {
                KillTimer(hwnd, TIMER_DEBOUNCE_EVAL);
                EvaluateTaskbarState();
                return 0;
            }
            if (wParam == TIMER_DELAY_COMMIT) {
                KillTimer(hwnd, TIMER_DELAY_COMMIT);
                EvaluateTaskbarState();
                return 0;
            }
            if (wParam == TIMER_BACKUP_POLL || wParam == TIMER_HOVER_CHECK) {
                EvaluateTaskbarState();
                return 0;
            }
            break;

        case WM_APP_SETTINGS_CHANGED:
        case WM_APP_EVALUATE_NOW:
            EvaluateTaskbarState();
            return 0;

        case WM_CLOSE:
            PostQuitMessage(0);
            return 0;

        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void InstallWinEventHooks() {
    auto addHook = [](DWORD eventMin, DWORD eventMax) {
        // No usar WINEVENT_SKIPOWNPROCESS para detectar también ventanas del Explorador de archivos.
        HWINEVENTHOOK hook = SetWinEventHook(
            eventMin,
            eventMax,
            nullptr,
            WinEventProc,
            0,
            0,
            WINEVENT_OUTOFCONTEXT);
        if (hook) {
            g_winEventHooks.push_back(hook);
        }
    };

    addHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND);
    addHook(EVENT_SYSTEM_MOVESIZEEND, EVENT_SYSTEM_MOVESIZEEND);
    addHook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND);
    addHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_HIDE);
    addHook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE);
}

void UninstallWinEventHooks() {
    for (HWINEVENTHOOK hook : g_winEventHooks) {
        if (hook) {
            UnhookWinEvent(hook);
        }
    }
    g_winEventHooks.clear();
}

// ============================================================================
// Hilo de trabajo dedicado (no bloquea el hilo principal de explorer.exe)
// ============================================================================

DWORD WINAPI WorkerThreadProc(LPVOID /*lpParam*/) {
    // Esperar a que Shell_TrayWnd exista y confirmar que pertenece a este proceso explorer.exe.
    // (Evita activarse en procesos explorer.exe secundarios de carpetas).
    bool isShellProcess = false;
    for (int attempt = 0; attempt < 60 && !g_stopRequested.load(std::memory_order_acquire); ++attempt) {
        HWND hTray = FindWindowW(L"Shell_TrayWnd", nullptr);
        if (hTray) {
            DWORD trayPid = 0;
            GetWindowThreadProcessId(hTray, &trayPid);
            if (trayPid == GetCurrentProcessId()) {
                isShellProcess = true;
            }
            break;
        }
        Sleep(250);
    }

    if (!isShellProcess || g_stopRequested.load(std::memory_order_acquire)) {
        Wh_Log(L"SmartTaskbar: Este proceso explorer.exe no es el Shell principal o se solicitó detención.");
        return 0;
    }

    // Obtener la instancia de la propia DLL del mod para aislar la clase de ventana.
    HMODULE hModInst = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&WorkerThreadProc),
            &hModInst)) {
        hModInst = GetModuleHandleW(nullptr);
    }

    WNDCLASSW wc = {};
    wc.lpfnWndProc = MsgWindowProc;
    wc.hInstance = hModInst;
    wc.lpszClassName = kMsgWindowClass;
    if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        Wh_Log(L"SmartTaskbar: Error al registrar la clase de ventana interna (%lu).", GetLastError());
        return 1;
    }

    HWND msgWnd = CreateWindowExW(
        0,
        kMsgWindowClass,
        L"",
        0,
        0, 0, 0, 0,
        HWND_MESSAGE,
        nullptr,
        hModInst,
        nullptr);

    if (!msgWnd) {
        Wh_Log(L"SmartTaskbar: Error al crear la ventana de mensajes interna.");
        UnregisterClassW(kMsgWindowClass, hModInst);
        return 1;
    }

    g_msgWnd.store(msgWnd, std::memory_order_release);

    InstallWinEventHooks();
    SetTimer(msgWnd, TIMER_BACKUP_POLL, kBackupPollMs, nullptr);

    // Evaluación inicial inmediata.
    EvaluateTaskbarState();

    MSG msg;
    while (!g_stopRequested.load(std::memory_order_acquire) &&
           GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    // Limpieza estricta antes de salir: restaurar siempre la barra de tareas.
    UpdateHoverTimerState(false);
    KillTimer(msgWnd, TIMER_DEBOUNCE_EVAL);
    KillTimer(msgWnd, TIMER_DELAY_COMMIT);
    KillTimer(msgWnd, TIMER_BACKUP_POLL);
    UninstallWinEventHooks();

    RestoreAllPerMonitorTaskbars();
    RestoreNativeAutoHideIfModified();
    g_monitorStates.clear();

    g_msgWnd.store(nullptr, std::memory_order_release);
    DestroyWindow(msgWnd);
    UnregisterClassW(kMsgWindowClass, hModInst);

    Wh_Log(L"SmartTaskbar: Hilo de trabajo finalizado y barra de tareas restaurada.");
    return 0;
}

} // namespace

// ============================================================================
// Puntos de entrada oficiales de Windhawk
// ============================================================================

BOOL Wh_ModInit() {
    Wh_Log(L"SmartTaskbar: Inicializando mod...");
    LoadSettings();

    g_stopRequested.store(false, std::memory_order_release);
    g_workerThread = CreateThread(nullptr, 0, WorkerThreadProc, nullptr, 0, &g_workerThreadId);
    if (!g_workerThread) {
        Wh_Log(L"SmartTaskbar: No se pudo crear el hilo de trabajo.");
        return FALSE;
    }

    return TRUE;
}

void Wh_ModUninit() {
    Wh_Log(L"SmartTaskbar: Deteniendo mod...");
    g_stopRequested.store(true, std::memory_order_release);

    if (g_workerThread) {
        HWND msgWnd = g_msgWnd.load(std::memory_order_acquire);
        if (msgWnd && IsWindow(msgWnd)) {
            PostMessageW(msgWnd, WM_CLOSE, 0, 0);
        } else if (g_workerThreadId != 0) {
            PostThreadMessageW(g_workerThreadId, WM_QUIT, 0, 0);
        }
        WaitForSingleObject(g_workerThread, 3000);
        CloseHandle(g_workerThread);
        g_workerThread = nullptr;
        g_workerThreadId = 0;
    }
}

void Wh_ModSettingsChanged() {
    Wh_Log(L"SmartTaskbar: Recargando configuración...");
    LoadSettings();

    HWND msgWnd = g_msgWnd.load(std::memory_order_acquire);
    if (msgWnd && IsWindow(msgWnd)) {
        PostMessageW(msgWnd, WM_APP_SETTINGS_CHANGED, 0, 0);
    }
}
