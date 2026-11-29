#pragma comment(lib, "comctl32.lib")
#pragma comment(linker,"/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")
#define STRICT
#define OPTPARSE_IMPLEMENTATION
#define OPTPARSE_API static
#include <windows.h>
#include <Windowsx.h>
#include <Commctrl.h>
#include <shellapi.h>
#include <stdbool.h>
#include <stdint.h>
#include <wchar.h>
#include <Strsafe.h>
#include "optparse.h"
#include "resource.h"

#if defined (DEBUG) | defined (_DEBUG)
#define DEBUG_PRINTF(fmt, ...) \
		{ \
			WCHAR buffer[1024]; \
			StringCchPrintf(buffer, ARRAYSIZE(buffer), fmt, __VA_ARGS__); \
			OutputDebugString(buffer); \
		}
#else
#define DEBUG_PRINTF(fmt, ...)
#endif

#define WM_NOTIFYICON		(WM_USER + 1)
#define IDM_EXIT			(WM_USER + 2)
#define IDM_MONITOR			(WM_USER + 3)
#define WM_CLICK_LOGGED		(WM_USER + 4)

#define IDC_TEST_BUTTON		1001
#define IDC_HEADER_LABEL	1002
#define IDC_TIMING_LIST		1003
#define IDC_STATUS_LABEL	1004
#define IDC_CLEAR_BUTTON	1005

#define CLICK_HISTORY_SIZE	15


typedef enum
{
	MOUSE_BUTTON_UNKNOWN = -1,
	MOUSE_BUTTON_LEFT,
	MOUSE_BUTTON_RIGHT,
	MOUSE_BUTTON_MIDDLE,
	MOUSE_BUTTON_X1,
	MOUSE_BUTTON_X2,
	MOUSE_BUTTON_COUNT
} MouseButton;

typedef struct
{
	bool isMonitored;
	bool isBlocked;
	bool hasPreviousTime;
	bool hasPreviousDownTime;
	uint32_t blocks;
	uint64_t previousTime;
	uint64_t previousDownTime;
	uint64_t threshold;
	uint32_t thresholdMs;
} MOUSEBUTTONDATA;

typedef struct
{
	uint32_t seq;
	MouseButton button;
	double upToDownMs;
	double downToDownMs;
	bool blocked;
} CLICKLOGENTRY;

static LRESULT CALLBACK WindowProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam);
static LRESULT CALLBACK MonitorWndProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam);
static LRESULT CALLBACK LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam);
static inline ATOM RegisterInvisibleClass(const HINSTANCE hInstance);
static bool AddNotifyIcon(const HINSTANCE hInstance, const HWND hWnd, const bool restore);
static void RemoveNotifyIcon();
static bool InstallMSLLHook();
static void UninstallMSLLHook();
static void ProcessCommandLineArgs();
static void PrepareMouseButtonData();
static void SetDoubleClickThreshold(const int threshold, const MouseButton button);
static void ShowContextMenu(const HWND hWnd, const int x, const int y);
static void ShowMonitorWindow(const HINSTANCE hInstance);
static void RefreshMonitorList();
static void RecordClickEvent(const MouseButton button, const double upToDownMs, const double downToDownMs, const bool blocked);
static void CDECL ShowErrorMessageBox(LPCWSTR message, ...);
static MouseButton GetButtonByWParam(const WPARAM wParam, const PMSLLHOOKSTRUCT pdata);
static LPCWSTR GetButtonName(const MouseButton button);

static LPCWSTR APPNAME = L"Mouse Debouncer";
static LPCWSTR CLASSNAME = L"MouseDebouncerWndClass";
static LPCWSTR MONITOR_CLASSNAME = L"MouseDebouncerMonitorClass";

static HHOOK msll_hook = NULL;
static NOTIFYICONDATA notify_icon_data;
static MOUSEBUTTONDATA mouse_button_data[MOUSE_BUTTON_COUNT];
static const int32_t double_click_threshold_ms_max = 500;
static const int32_t double_click_threshold_ms_min = 1;
static uint32_t double_click_threshold_ms = 60;
static uint64_t counts_per_second;
static bool use_qpc = true;

static CLICKLOGENTRY click_history[CLICK_HISTORY_SIZE];
static uint32_t click_history_head = 0;
static uint32_t click_history_count = 0;
static uint32_t click_sequence = 0;

static HWND monitor_hwnd = NULL;
static HWND monitor_test_btn = NULL;
static HWND monitor_header_lbl = NULL;
static HWND monitor_list = NULL;
static HWND monitor_status_lbl = NULL;
static HWND monitor_clear_btn = NULL;
static HFONT monitor_ui_font = NULL;
static HFONT monitor_mono_font = NULL;
static ATOM monitor_class_atom = 0;

int CALLBACK wWinMain(_In_ HINSTANCE hInstance, _In_opt_ HINSTANCE hPrevInstance, _In_ PWSTR lpCmdLine, _In_ int nCmdShow)
{
	UNREFERENCED_PARAMETER(hPrevInstance);
	UNREFERENCED_PARAMETER(lpCmdLine);
	UNREFERENCED_PARAMETER(nCmdShow);

	// Enable Per-Monitor V2 DPI awareness for crisp dialogs, tray icons, and menu positioning on Windows 10/11.
	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

	// Limit the application to one instance.
	const HANDLE mutex = CreateMutex(NULL, TRUE, L"{05B95384-625D-491A-A326-94758957C021}");
	if (!mutex)
	{
		ShowErrorMessageBox(L"The mutex could not be created!\nError code: %lu", GetLastError());
		return EXIT_FAILURE;
	}
	if (GetLastError() == ERROR_ALREADY_EXISTS || GetLastError() == ERROR_ACCESS_DENIED)
	{
		ShowErrorMessageBox(L"Only one instance at a time!");
		CloseHandle(mutex);
		return EXIT_SUCCESS;
	}

	ProcessCommandLineArgs();
	PrepareMouseButtonData();

	const ATOM atom = RegisterInvisibleClass(hInstance);
	if (atom)
	{
		// hWndParent is not HWND_MESSAGE because message-only windows don't receive broadcast messages like TaskbarCreated.
		if (!CreateWindow(CLASSNAME, APPNAME, 0, 0, 0, 0, 0, NULL, NULL, hInstance, NULL))
		{
			ShowErrorMessageBox(L"The window couldn't be created.\nError code: %lu", GetLastError());
			PostQuitMessage(1);
		}
	}
	else
	{
		ShowErrorMessageBox(L"The window class couldn't be registered.\nError code: %lu", GetLastError());
		PostQuitMessage(1);
	}

	// Start the message loop.
	// Set hWnd to NULL because WM_QUIT will be sent to the message loop thread, not to any particular window.
	// If the function retrieves WM_QUIT, the return value is zero.
	MSG msg;
	BOOL ret;
	while ((ret = GetMessage(&msg, NULL, 0, 0)) != 0)
	{
		if (ret != -1)
		{
			TranslateMessage(&msg);
			DispatchMessage(&msg);
		}
		else
		{
			// It's extremely unlikely that GetMessage() will return -1 but just in case try to release the important stuff.
			ShowErrorMessageBox(L"An unexpected error has occured.\nError code: %lu", GetLastError());
			UninstallMSLLHook();
			ReleaseMutex(mutex);
			CloseHandle(mutex);
			return GetLastError();
		}
	}

	if (atom) UnregisterClass(CLASSNAME, hInstance);
	ReleaseMutex(mutex);
	CloseHandle(mutex);

	// Return the exit code passed to PostQuitMessage().
	return (int)msg.wParam;
}

static LRESULT CALLBACK WindowProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
	// This message is needed for restoring the notification icon after a explorer crash.
	static UINT wm_taskbarcreated;

	switch (uMsg)
	{
		case WM_CREATE:
			// Add NotifyIcon to the taskbar ("system tray") and install the hook.
			if (!AddNotifyIcon(((LPCREATESTRUCT)lParam)->hInstance, hWnd, false) || !InstallMSLLHook())
				return -1; // destroy the window
			wm_taskbarcreated = RegisterWindowMessage(L"TaskbarCreated");
			return 0;
		case WM_NOTIFYICON:
			// With NOTIFYICON_VERSION_4 LOWORD(lParam) contains notification events (WM_CONTEXTMENU, NIN_SELECT, ..).
			switch (LOWORD(lParam))
			{
				case NIN_SELECT:
				case NIN_KEYSELECT:
					ShowMonitorWindow((HINSTANCE)GetModuleHandle(NULL));
					return 0;
				case WM_CONTEXTMENU:
					ShowContextMenu(hWnd, GET_X_LPARAM(wParam), GET_Y_LPARAM(wParam));
					return 0;
				default: ;
			}
			break;
		case WM_COMMAND:
			// If the message source is a menu, the lower word of wParam contains the menu identifier (IDM_*).
			switch (LOWORD(wParam))
			{
				case IDM_MONITOR:
					ShowMonitorWindow((HINSTANCE)GetModuleHandle(NULL));
					return 0;
				case IDM_EXIT:
					PostMessage(hWnd, WM_CLOSE, 0, 0);
					return 0;
				default: ;
			}
			break;
		case WM_CLOSE:
			// Destroy the window and send WM_DESTROY to deactivate it.
			DestroyWindow(hWnd);
			break;
		case WM_DESTROY:
			// Free the icon and post a WM_QUIT message to the thread's message queue.
			if (monitor_hwnd)
			{
				DestroyWindow(monitor_hwnd);
				monitor_hwnd = NULL;
			}
			UninstallMSLLHook();
			RemoveNotifyIcon();
			PostQuitMessage(0);
			return 0;
		default:
			if (wm_taskbarcreated != 0 && uMsg == wm_taskbarcreated)
				AddNotifyIcon((HINSTANCE)GetModuleHandle(NULL), hWnd, true);
			break;
	}

	// Pass all unhandled messages to DefWindowProc.
	return DefWindowProc(hWnd, uMsg, wParam, lParam);
}

static LRESULT CALLBACK LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam)
{
	if (nCode == HC_ACTION && wParam != WM_MOUSEMOVE)
	{
		// MSLLHOOKSTRUCT is needed to differentiate between XBUTTON1 & XBUTTON2 and to get the message's time stamp.
		const PMSLLHOOKSTRUCT pdata = (PMSLLHOOKSTRUCT)lParam;
		const MouseButton pressedButton = GetButtonByWParam(wParam, pdata);

		if (pressedButton >= 0 && mouse_button_data[pressedButton].isMonitored)
		{
			uint64_t currentTime;
			if (use_qpc)
			{
				LARGE_INTEGER li;
				QueryPerformanceCounter(&li);
				currentTime = (uint64_t)li.QuadPart;
			}
			else
			{
				currentTime = pdata->time;
			}

			switch (wParam)
			{
				case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN: case WM_XBUTTONDOWN:
				{
					double upToDownMs = -1.0;
					double downToDownMs = -1.0;
					bool shouldBlock = false;

					if (mouse_button_data[pressedButton].hasPreviousDownTime)
					{
						const uint64_t downElapsed = use_qpc
							? (currentTime - mouse_button_data[pressedButton].previousDownTime)
							: (uint64_t)(DWORD)((DWORD)currentTime - (DWORD)mouse_button_data[pressedButton].previousDownTime);
						downToDownMs = use_qpc ? ((double)downElapsed * 1000.0 / (double)counts_per_second) : (double)downElapsed;
					}

					if (!mouse_button_data[pressedButton].isBlocked && mouse_button_data[pressedButton].hasPreviousTime)
					{
						const uint64_t elapsedTime = use_qpc
							? (currentTime - mouse_button_data[pressedButton].previousTime)
							: (uint64_t)(DWORD)((DWORD)currentTime - (DWORD)mouse_button_data[pressedButton].previousTime);
						upToDownMs = use_qpc ? ((double)elapsedTime * 1000.0 / (double)counts_per_second) : (double)elapsedTime;

						if (elapsedTime <= mouse_button_data[pressedButton].threshold)
							shouldBlock = true;
					}

					mouse_button_data[pressedButton].previousDownTime = currentTime;
					mouse_button_data[pressedButton].hasPreviousDownTime = true;

					if (shouldBlock)
					{
						mouse_button_data[pressedButton].isBlocked = true;
						mouse_button_data[pressedButton].blocks++;
						RecordClickEvent(pressedButton, upToDownMs, downToDownMs, true);
						DEBUG_PRINTF(L"blocked 0x%04X (%.2f ms)\n", (unsigned int)wParam, upToDownMs);
						// Return nonzero value to prevent the system from passing the message to the rest of the hook chain.
						return 1;
					}

					RecordClickEvent(pressedButton, upToDownMs, downToDownMs, false);
					break;
				}
				case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MBUTTONUP: case WM_XBUTTONUP:
				{
					// The corresponding button up event should be blocked too..
					if (mouse_button_data[pressedButton].isBlocked)
					{
						mouse_button_data[pressedButton].isBlocked = false;
						return 1;
					}

					mouse_button_data[pressedButton].previousTime = currentTime;
					mouse_button_data[pressedButton].hasPreviousTime = true;
					break;
				}
				default: ;
			}
		}
	}
	// First parameter is optional and apparently ignored anyway.
	return CallNextHookEx(msll_hook, nCode, wParam, lParam);
}

static inline ATOM RegisterInvisibleClass(const HINSTANCE hInstance)
{
	// Set the few window class information required for creating an invisible window.
	WNDCLASSEX wc = { 0 };
	wc.cbSize = sizeof(WNDCLASSEX);
	wc.lpfnWndProc = (WNDPROC)WindowProc;
	wc.hInstance = hInstance;
	wc.lpszClassName = CLASSNAME;

	// Register the window class for subsequent use of CreateWindow.
	return RegisterClassEx(&wc);
}

static bool AddNotifyIcon(const HINSTANCE hInstance, const HWND hWnd, const bool restore)
{
	if (!restore)
	{
		notify_icon_data.cbSize = sizeof(NOTIFYICONDATA);
		notify_icon_data.hWnd = hWnd;
		// Using uID instead of guidItem because GUIDs are such a hassle (dependent on path, ..).
		notify_icon_data.uID = IDI_MAINICON;
		notify_icon_data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
		notify_icon_data.uCallbackMessage = WM_NOTIFYICON;
		// Using NOTIFYICON_VERSION_4 because it's recommended for Windows Vista and later.
		notify_icon_data.uVersion = NOTIFYICON_VERSION_4;

		StringCchCopy(notify_icon_data.szTip, ARRAYSIZE(notify_icon_data.szTip), APPNAME);

		// Using LoadIconMetric to ensure that the correct icon is loaded and scaled appropriately.
		if (FAILED(LoadIconMetric(hInstance, MAKEINTRESOURCE(IDI_NOTIFYICON), LIM_SMALL, &notify_icon_data.hIcon)))
		{
			ShowErrorMessageBox(L"The icon couldn't be loaded.");
			return false;
		}
	}
	
	// Try to add the icon to the notification area...
	if (!Shell_NotifyIcon(NIM_ADD, &notify_icon_data))
	{
		ShowErrorMessageBox(L"The notify icon couldn't be added.\nError code: %lu", GetLastError());
		return false;
	}

	// ...and to set it's version.
	if (!Shell_NotifyIcon(NIM_SETVERSION, &notify_icon_data))
	{
		ShowErrorMessageBox(L"The requested NOTIFYICON_VERSION_4 isn't supported.");
		return false;
	}

	return true;
}

static void RemoveNotifyIcon()
{
	// Remove the icon from the notification area.
	Shell_NotifyIcon(NIM_DELETE, &notify_icon_data);
	// The icon has to be destroyed because it was retrieved by LoadIconMetric.
	DestroyIcon(notify_icon_data.hIcon);
}

static bool InstallMSLLHook()
{
	msll_hook = SetWindowsHookEx(WH_MOUSE_LL, LowLevelMouseProc, NULL, 0);
	if (!msll_hook)
	{
		ShowErrorMessageBox(L"The mouse hook couldn't be installed.\nError code: %lu", GetLastError());
		return false;
	}
	return true;
}

static void UninstallMSLLHook()
{
	if (msll_hook)
	{
		UnhookWindowsHookEx(msll_hook);
		msll_hook = NULL;
	}
}

static void ProcessCommandLineArgs()
{
	struct optparse_long longopts[] =
	{
		{ L"qpc", L'q', OPTPARSE_NONE },
		{ L"no-qpc", L'n', OPTPARSE_NONE },
		{ L"threshold", L't', OPTPARSE_REQUIRED },
		{ L"left", L'l', OPTPARSE_OPTIONAL },
		{ L"right", L'r', OPTPARSE_OPTIONAL },
		{ L"middle", L'm', OPTPARSE_OPTIONAL },
		{ L"four", L'b', OPTPARSE_OPTIONAL },
		{ L"five", L'f', OPTPARSE_OPTIONAL },
		{ 0 }
	};

	int option;
	struct optparse options;

	optparse_init(&options, __wargv);

	while ((option = optparse_long(&options, longopts, NULL)) != -1)
	{
		switch (option)
		{
			case L'q':
				use_qpc = true;
				break;
			case L'n':
				use_qpc = false;
				break;
			case L't':
				SetDoubleClickThreshold(_wtoi(options.optarg), MOUSE_BUTTON_COUNT);
				break;
			case L'l':
				mouse_button_data[MOUSE_BUTTON_LEFT].isMonitored = true;
				if (options.optarg) SetDoubleClickThreshold(_wtoi(options.optarg), MOUSE_BUTTON_LEFT);
				break;
			case L'r':
				mouse_button_data[MOUSE_BUTTON_RIGHT].isMonitored = true;
				if (options.optarg) SetDoubleClickThreshold(_wtoi(options.optarg), MOUSE_BUTTON_RIGHT);
				break;
			case L'm':
				mouse_button_data[MOUSE_BUTTON_MIDDLE].isMonitored = true;
				if (options.optarg) SetDoubleClickThreshold(_wtoi(options.optarg), MOUSE_BUTTON_MIDDLE);
				break;
			case L'b':
				mouse_button_data[MOUSE_BUTTON_X1].isMonitored = true;
				if (options.optarg) SetDoubleClickThreshold(_wtoi(options.optarg), MOUSE_BUTTON_X1);
				break;
			case L'f':
				mouse_button_data[MOUSE_BUTTON_X2].isMonitored = true;
				if (options.optarg) SetDoubleClickThreshold(_wtoi(options.optarg), MOUSE_BUTTON_X2);
				break;
			default:;
		}
	}
}

static void PrepareMouseButtonData()
{
	LARGE_INTEGER freq;
	if (use_qpc && !QueryPerformanceFrequency(&freq))
	{
		// That shouldn't happen for systems that run on Windows XP or later.
		ShowErrorMessageBox(
			L"Apparently your system doesn't support the high-resolution performance counter.\n"
			L"Switching to the ordinary timing method now.");
		use_qpc = false;
	}
	else if (use_qpc)
	{
		counts_per_second = (uint64_t)freq.QuadPart;
	}

	// Set the individual button thresholds to the global threshold if they weren't specified in the launch options.
	bool isButtonSpecified = false;
	for (int i = MOUSE_BUTTON_COUNT; i--;)
	{
		if (!mouse_button_data[i].thresholdMs)
			mouse_button_data[i].thresholdMs = double_click_threshold_ms;

		if (use_qpc)
			// Precompute counts per thresholdMs to avoid division in the hook callback.
			mouse_button_data[i].threshold = ((uint64_t)mouse_button_data[i].thresholdMs * counts_per_second) / 1000;
		else
			mouse_button_data[i].threshold = mouse_button_data[i].thresholdMs;

		if (mouse_button_data[i].isMonitored)
			isButtonSpecified = true;
	}

	// Default the monitored button to the left one if none were specified in the launch options.
	if (!isButtonSpecified)
		mouse_button_data[MOUSE_BUTTON_LEFT].isMonitored = true;
}

static void SetDoubleClickThreshold(const int threshold, const MouseButton button)
{
	// Set double click threshold for passed button if in value range.
	if (threshold >= double_click_threshold_ms_min && threshold <= double_click_threshold_ms_max)
	{
		// Exception: Set the general threshold if MOUSE_BUTTON_COUNT was passed.
		if (button == MOUSE_BUTTON_COUNT)
			double_click_threshold_ms = threshold;
		else
			mouse_button_data[button].thresholdMs = threshold;
	}
	else
		ShowErrorMessageBox(L"Invalid threshold for '%s Mouse Button': %d (min: %I32dms max: %I32dms)",
			GetButtonName(button), threshold, double_click_threshold_ms_min, double_click_threshold_ms_max);
}

static void ShowContextMenu(const HWND hWnd, const int x, const int y)
{
	// The current window must be the foreground window before calling TrackPopupMenu.
	// Otherwise, the menu will not disappear when the user clicks outside of the menu.
	SetForegroundWindow(hWnd);

	const HMENU hMenu = CreatePopupMenu();
	if (hMenu)
	{
		WCHAR buffer[64];
		uint32_t totalblocks = 0;

		// Calculate total blocked clicks.
		for (int i = MOUSE_BUTTON_COUNT; i--;)
			totalblocks += mouse_button_data[i].blocks;

		// Add general information.
		StringCchPrintf(buffer, 64, L"General\t%6I32u blocks       %03I32u ms", totalblocks, double_click_threshold_ms);
		InsertMenu(hMenu, -1, MF_BYPOSITION | MF_STRING | MF_GRAYED, 0, buffer);
		InsertMenu(hMenu, -1, MF_BYPOSITION | MF_SEPARATOR, 0, NULL);

		// Add individual button information.
		for (int i = 0; i < MOUSE_BUTTON_COUNT; i++)
		{
			if (mouse_button_data[i].isMonitored)
			{
				StringCchPrintf(buffer, 64, L"%s Mouse Button\t%6I32u blocks       %03I32u ms",
				                GetButtonName(i), mouse_button_data[i].blocks, mouse_button_data[i].thresholdMs);
				InsertMenu(hMenu, -1, MF_BYPOSITION | MF_STRING | MF_GRAYED, 0, buffer);
			}
		}

		// Add monitor & exit items.
		InsertMenu(hMenu, -1, MF_BYPOSITION | MF_SEPARATOR, 0, NULL);
		InsertMenu(hMenu, -1, MF_BYPOSITION | MF_STRING, IDM_MONITOR, L"Click Timing Monitor...");
		InsertMenu(hMenu, -1, MF_BYPOSITION | MF_STRING, IDM_EXIT, L"Exit");

		// The window does not receive a WM_COMMAND message from the menu until the function returns.
		TrackPopupMenu(hMenu, TPM_BOTTOMALIGN, x, y, 0, hWnd, NULL);
		PostMessage(hWnd, WM_NULL, 0, 0);
		DestroyMenu(hMenu);
	}
	else
	{
		ShowErrorMessageBox(L"The popup menu couldn't be created.\nError code: %lu", GetLastError());
		PostMessage(hWnd, WM_CLOSE, 0, 0);
	}
}

static void RecordClickEvent(const MouseButton button, const double upToDownMs, const double downToDownMs, const bool blocked)
{
	CLICKLOGENTRY* entry = &click_history[click_history_head];
	entry->seq = ++click_sequence;
	entry->button = button;
	entry->upToDownMs = upToDownMs;
	entry->downToDownMs = downToDownMs;
	entry->blocked = blocked;

	click_history_head = (click_history_head + 1) % CLICK_HISTORY_SIZE;
	if (click_history_count < CLICK_HISTORY_SIZE)
		click_history_count++;

	if (monitor_hwnd && IsWindowVisible(monitor_hwnd))
		PostMessage(monitor_hwnd, WM_CLICK_LOGGED, 0, 0);
}

static void LayoutMonitorControls(const HWND hWnd)
{
	RECT rc;
	GetClientRect(hWnd, &rc);

	const UINT dpi = GetDpiForWindow(hWnd);
	const int pad = MulDiv(10, dpi, 96);
	const int gap = MulDiv(8, dpi, 96);
	const int testBtnH = MulDiv(60, dpi, 96);
	const int headerH = MulDiv(20, dpi, 96);
	const int bottomH = MulDiv(28, dpi, 96);
	const int clearBtnW = MulDiv(80, dpi, 96);

	const int width = rc.right - rc.left;
	const int height = rc.bottom - rc.top;
	const int contentW = (width > pad * 2) ? (width - pad * 2) : 100;

	int y = pad;
	if (monitor_test_btn)
		MoveWindow(monitor_test_btn, pad, y, contentW, testBtnH, TRUE);
	y += testBtnH + gap;

	if (monitor_header_lbl)
		MoveWindow(monitor_header_lbl, pad, y, contentW, headerH, TRUE);
	y += headerH + MulDiv(2, dpi, 96);

	const int listH = height - y - pad - gap - bottomH;
	if (monitor_list)
		MoveWindow(monitor_list, pad, y, contentW, (listH > 40) ? listH : 40, TRUE);

	const int bottomY = height - pad - bottomH;
	if (monitor_status_lbl)
		MoveWindow(monitor_status_lbl, pad, bottomY + MulDiv(5, dpi, 96), contentW - clearBtnW - gap, bottomH - MulDiv(5, dpi, 96), TRUE);
	if (monitor_clear_btn)
		MoveWindow(monitor_clear_btn, width - pad - clearBtnW, bottomY, clearBtnW, bottomH, TRUE);
}

static void RefreshMonitorList()
{
	if (!monitor_list)
		return;

	SendMessage(monitor_list, WM_SETREDRAW, FALSE, 0);
	SendMessage(monitor_list, LB_RESETCONTENT, 0, 0);

	for (uint32_t i = 0; i < click_history_count; i++)
	{
		const uint32_t idx = (click_history_head + CLICK_HISTORY_SIZE - 1 - i) % CLICK_HISTORY_SIZE;
		const CLICKLOGENTRY* e = &click_history[idx];

		WCHAR upStr[24];
		WCHAR downStr[24];
		if (e->upToDownMs >= 0.0)
			StringCchPrintf(upStr, ARRAYSIZE(upStr), L"%7.1f ms", e->upToDownMs);
		else
			StringCchCopy(upStr, ARRAYSIZE(upStr), L"       -  ");

		if (e->downToDownMs >= 0.0)
			StringCchPrintf(downStr, ARRAYSIZE(downStr), L"%7.1f ms", e->downToDownMs);
		else
			StringCchCopy(downStr, ARRAYSIZE(downStr), L"       -  ");

		WCHAR line[128];
		StringCchPrintf(line, ARRAYSIZE(line), L"#%3u  %-6s  %s  %s  %s",
			e->seq,
			GetButtonName(e->button),
			upStr,
			downStr,
			e->blocked ? L"BLOCKED" : L"OK");
		SendMessage(monitor_list, LB_ADDSTRING, 0, (LPARAM)line);
	}

	SendMessage(monitor_list, WM_SETREDRAW, TRUE, 0);
	InvalidateRect(monitor_list, NULL, TRUE);

	if (monitor_status_lbl)
	{
		uint32_t totalBlocks = 0;
		for (int i = 0; i < MOUSE_BUTTON_COUNT; i++)
			totalBlocks += mouse_button_data[i].blocks;

		WCHAR status[128];
		StringCchPrintf(status, ARRAYSIZE(status), L"Blocked: %I32u  |  Last %u of %u clicks",
			totalBlocks, click_history_count, (uint32_t)CLICK_HISTORY_SIZE);
		SetWindowText(monitor_status_lbl, status);
	}
}

static LRESULT CALLBACK MonitorWndProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
	switch (uMsg)
	{
		case WM_CREATE:
		{
			const HINSTANCE hInst = ((LPCREATESTRUCT)lParam)->hInstance;
			const UINT dpi = GetDpiForWindow(hWnd);

			monitor_ui_font = CreateFont(
				-MulDiv(9, dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
				DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
				DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
			monitor_mono_font = CreateFont(
				-MulDiv(9, dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
				DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
				FIXED_PITCH | FF_MODERN, L"Consolas");

			monitor_test_btn = CreateWindowEx(
				0, L"BUTTON", L"Click Here to Test\n(Monitored clicks anywhere are also logged)",
				WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON | BS_MULTILINE,
				0, 0, 0, 0, hWnd, (HMENU)(INT_PTR)IDC_TEST_BUTTON, hInst, NULL);

			monitor_header_lbl = CreateWindowEx(
				0, L"STATIC", L"  #   Button    Up->Down  Down->Down  Status",
				WS_CHILD | WS_VISIBLE | SS_LEFT,
				0, 0, 0, 0, hWnd, (HMENU)(INT_PTR)IDC_HEADER_LABEL, hInst, NULL);

			monitor_list = CreateWindowEx(
				WS_EX_CLIENTEDGE, L"LISTBOX", NULL,
				WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOINTEGRALHEIGHT | LBS_NOSEL,
				0, 0, 0, 0, hWnd, (HMENU)(INT_PTR)IDC_TIMING_LIST, hInst, NULL);

			monitor_status_lbl = CreateWindowEx(
				0, L"STATIC", L"",
				WS_CHILD | WS_VISIBLE | SS_LEFT,
				0, 0, 0, 0, hWnd, (HMENU)(INT_PTR)IDC_STATUS_LABEL, hInst, NULL);

			monitor_clear_btn = CreateWindowEx(
				0, L"BUTTON", L"Clear",
				WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
				0, 0, 0, 0, hWnd, (HMENU)(INT_PTR)IDC_CLEAR_BUTTON, hInst, NULL);

			if (monitor_ui_font)
			{
				SendMessage(monitor_test_btn, WM_SETFONT, (WPARAM)monitor_ui_font, TRUE);
				SendMessage(monitor_status_lbl, WM_SETFONT, (WPARAM)monitor_ui_font, TRUE);
				SendMessage(monitor_clear_btn, WM_SETFONT, (WPARAM)monitor_ui_font, TRUE);
			}
			if (monitor_mono_font)
			{
				SendMessage(monitor_header_lbl, WM_SETFONT, (WPARAM)monitor_mono_font, TRUE);
				SendMessage(monitor_list, WM_SETFONT, (WPARAM)monitor_mono_font, TRUE);
			}

			LayoutMonitorControls(hWnd);
			RefreshMonitorList();
			return 0;
		}
		case WM_SIZE:
			LayoutMonitorControls(hWnd);
			return 0;
		case WM_GETMINMAXINFO:
		{
			LPMINMAXINFO mmi = (LPMINMAXINFO)lParam;
			UINT dpi = GetDpiForWindow(hWnd);
			if (!dpi) dpi = GetDpiForSystem();
			mmi->ptMinTrackSize.x = MulDiv(430, dpi, 96);
			mmi->ptMinTrackSize.y = MulDiv(320, dpi, 96);
			return 0;
		}
		case WM_CLICK_LOGGED:
			RefreshMonitorList();
			return 0;
		case WM_COMMAND:
			if (LOWORD(wParam) == IDC_CLEAR_BUTTON && HIWORD(wParam) == BN_CLICKED)
			{
				click_history_head = 0;
				click_history_count = 0;
				RefreshMonitorList();
				return 0;
			}
			break;
		case WM_CLOSE:
			// Hide instead of closing the tray application.
			ShowWindow(hWnd, SW_HIDE);
			return 0;
		case WM_DESTROY:
			if (monitor_ui_font) { DeleteObject(monitor_ui_font); monitor_ui_font = NULL; }
			if (monitor_mono_font) { DeleteObject(monitor_mono_font); monitor_mono_font = NULL; }
			monitor_test_btn = NULL;
			monitor_header_lbl = NULL;
			monitor_list = NULL;
			monitor_status_lbl = NULL;
			monitor_clear_btn = NULL;
			return 0;
		default:
			break;
	}

	return DefWindowProc(hWnd, uMsg, wParam, lParam);
}

static void ShowMonitorWindow(const HINSTANCE hInstance)
{
	if (!monitor_hwnd)
	{
		if (!monitor_class_atom)
		{
			WNDCLASSEX wc = { 0 };
			wc.cbSize = sizeof(WNDCLASSEX);
			wc.lpfnWndProc = MonitorWndProc;
			wc.hInstance = hInstance;
			wc.hIcon = LoadIcon(hInstance, MAKEINTRESOURCE(IDI_MAINICON));
			wc.hCursor = LoadCursor(NULL, IDC_ARROW);
			wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
			wc.lpszClassName = MONITOR_CLASSNAME;
			monitor_class_atom = RegisterClassEx(&wc);
		}

		if (monitor_class_atom)
		{
			const UINT dpi = GetDpiForSystem();
			const int winW = MulDiv(470, dpi, 96);
			const int winH = MulDiv(400, dpi, 96);

			monitor_hwnd = CreateWindowEx(
				0, MONITOR_CLASSNAME, L"Mouse Debouncer - Click Timing Monitor",
				WS_OVERLAPPEDWINDOW,
				CW_USEDEFAULT, CW_USEDEFAULT, winW, winH,
				NULL, NULL, hInstance, NULL);
		}
	}

	if (monitor_hwnd)
	{
		RefreshMonitorList();
		ShowWindow(monitor_hwnd, SW_SHOWNORMAL);
		SetForegroundWindow(monitor_hwnd);
	}
}

static void CDECL ShowErrorMessageBox(LPCWSTR message, ...)
{
	WCHAR buffer[1024];
	va_list args;
	va_start(args, message);
	StringCchVPrintf(buffer, ARRAYSIZE(buffer), message, args);
	va_end(args);

	// Set hWnd to NULL, so the message box will not have a owner window,
	// which is invisible anyway. With NULL it'll also show up in the taskbar.
	MessageBox(NULL, buffer, APPNAME, MB_OK | MB_ICONERROR);
}

static inline MouseButton GetButtonByWParam(const WPARAM wParam, const PMSLLHOOKSTRUCT pdata)
{
	switch (wParam)
	{
		case WM_LBUTTONDOWN: case WM_LBUTTONUP:
			return MOUSE_BUTTON_LEFT;
		case WM_RBUTTONDOWN: case WM_RBUTTONUP:
			return MOUSE_BUTTON_RIGHT;
		case WM_MBUTTONDOWN: case WM_MBUTTONUP:
			return MOUSE_BUTTON_MIDDLE;
		case WM_XBUTTONDOWN: case WM_XBUTTONUP:
			if (HIWORD(pdata->mouseData) == XBUTTON1) return MOUSE_BUTTON_X1;
			if (HIWORD(pdata->mouseData) == XBUTTON2) return MOUSE_BUTTON_X2;
			return MOUSE_BUTTON_UNKNOWN;
		default: 
			return MOUSE_BUTTON_UNKNOWN; // That shouldn't happen..
	}
}

static LPCWSTR GetButtonName(const MouseButton button)
{
	switch (button)
	{
		case MOUSE_BUTTON_LEFT:	return L"Left";
		case MOUSE_BUTTON_RIGHT: return L"Right";
		case MOUSE_BUTTON_MIDDLE: return L"Middle";
		case MOUSE_BUTTON_X1: return L"4th";
		case MOUSE_BUTTON_X2: return L"5th";
		case MOUSE_BUTTON_COUNT: return L"Every";
		default: return NULL;
	}
}
