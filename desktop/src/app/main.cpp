// File: main.cpp
// Author: Codex, 2026-11-18
// Purpose: Native controller and host windows for Remote Desk.
// Copyright: Remote Desk project contributors.

#include <winsock2.h>
#include <commctrl.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <ole2.h>
#include <shlobj.h>
#include <shellapi.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstring>
#include <future>
#include <functional>
#include <memory>
#include <utility>

#include "cli.h"
#include "preferences.h"
#include "session/filetransfer.h"
#include "session/screen.h"
#include "session/terminal.h"
#include "transport/connection.h"
#include "ui/drawing.h"
#include "ui/resources.h"

#pragma comment(linker, "/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace
{

#ifdef REMOTE_DESK_HOST
constexpr bool IS_HOST = true;
constexpr wchar_t APP_CLASS[] = L"RemoteDesk.Host";
#else
constexpr bool IS_HOST = false;
constexpr wchar_t APP_CLASS[] = L"RemoteDesk.Pairing";
#endif // REMOTE_DESK_HOST

constexpr int WINDOW_WIDTH = 610;
constexpr int HOME_HEIGHT = IS_HOST ? 354 : 320;
constexpr int BASIC_SETTINGS_HEIGHT = 370;
constexpr int SETTINGS_HEIGHT = IS_HOST ? 434 : 494;
constexpr int FORM_X = 28;
constexpr int FORM_WIDTH = WINDOW_WIDTH - 2 * FORM_X;
constexpr int FIELD_HEIGHT = 38;
constexpr int ACTION_WIDTH = 104;
constexpr int ACTION_X = WINDOW_WIDTH - FORM_X - ACTION_WIDTH;
constexpr int PAIR_CODE_WIDTH = 224;
constexpr int PAIR_CODE_Y = 110;
constexpr int PAIR_CODE_HEIGHT = 64;
constexpr int PAIR_ACTION_X = FORM_X + PAIR_CODE_WIDTH + 12;
constexpr int PAIR_ACTION_Y = PAIR_CODE_Y + 12;
constexpr int PRESET_Y = 81;
constexpr int PRESET_HEIGHT = 34;
constexpr int ADDRESS_Y = 151;
constexpr int KEY_Y = 221;
constexpr int FINGERPRINT_Y = 291;
constexpr int TRANSPORT_Y = 359;
constexpr int FOOTER_HEIGHT = 56;
constexpr int FOOTER_BUTTON_INSET = 45;
constexpr int FOOTER_BUTTON_HEIGHT = 34;
constexpr int SHARE_ACTION_Y = 184;
constexpr int SHARE_ACTION_HEIGHT = 32;
constexpr int COPY_WIDTH = 112;
constexpr int PERMISSIONS_Y = IS_HOST ? 250 : 220;
constexpr int PERMISSION_ROW_HEIGHT = 34;
constexpr int PERMISSION_COLUMNS = 2;
constexpr int PERMISSION_GAP = 16;
constexpr int PERMISSION_WIDTH = (FORM_WIDTH - PERMISSION_GAP) / PERMISSION_COLUMNS;
constexpr size_t CUSTOM_RELAY = rd::RELAY_PRESETS.size();
constexpr UINT_PTR RELAY_CHECK_TIMER = 1;
constexpr UINT_PTR FILE_PROGRESS_TIMER = 2;
constexpr UINT_PTR AUTOMATION_TIMER = 3;
constexpr UINT_PTR COPY_FEEDBACK_TIMER = 4;
constexpr UINT_PTR BUTTON_SUBCLASS_ID = 1;
constexpr UINT SESSION_DATA_EVENT = WM_APP + 9;
constexpr size_t CLIPBOARD_TEXT_LIMIT = 64 * 1024;
constexpr size_t COMMAND_LIMIT = 8000;
#ifdef REMOTE_DESK_PUBLIC_BETA
constexpr std::array<UINT, CUSTOM_RELAY + 1> RELAY_LABELS{RID_RELAY_WUHAN, RID_RELAY_CUSTOM};
#else
constexpr std::array<UINT, CUSTOM_RELAY + 1> RELAY_LABELS{RID_RELAY_PVE, RID_RELAY_WUHAN, RID_RELAY_CUSTOM};
#endif // REMOTE_DESK_PUBLIC_BETA

enum RDControlId
{
	PairCodeId = 101,
	ConnectButtonId,
	SettingsButtonId,
	RelayAddressId,
	ApiKeyId,
	SaveButtonId,
	BackButtonId,
	CopyButtonId,
	FingerprintId,
	TransportId,
	AdvancedButtonId,
	RelayPresetId,
	TestRelayButtonId,
	SessionToolsButtonId,
	TerminalButtonId,
	AllowRemoteExecutionId,
	ShareClipboardId,
	AllowDirectId
};

std::wstring Text(UINT id)
{
	wchar_t *text = nullptr;
	const int size = LoadStringW(GetModuleHandleW(nullptr), id, reinterpret_cast<LPWSTR>(&text), 0);
	return size > 0 ? std::wstring(text, size) : std::wstring{};
}

std::wstring ReadEdit(HWND edit)
{
	const int size = GetWindowTextLengthW(edit);
	std::wstring value(static_cast<size_t>(size) + 1, L'\0');
	value.resize(static_cast<size_t>(GetWindowTextW(edit, value.data(), size + 1)));
	return value;
}

std::wstring FormatPairingCode(std::wstring_view code)
{
	return rd::IsPairingCode(code)
		? std::wstring(code.substr(0, 4)) + L" " + std::wstring(code.substr(4)) : std::wstring(code);
}

std::wstring Trim(std::wstring value)
{
	const auto start = value.find_first_not_of(L" \t\r\n");
	if (start == std::wstring::npos)
		return {};
	return value.substr(start, value.find_last_not_of(L" \t\r\n") - start + 1);
}

std::wstring NormalizeFingerprint(std::wstring value)
{
	value.erase(std::remove_if(value.begin(), value.end(), [](wchar_t character) {
		return character == L':' || character == L' ' || character == L'\t'
			|| character == L'\r' || character == L'\n';
	}), value.end());
	return value;
}

bool IsValidFingerprint(const std::wstring &fingerprint)
{
	return fingerprint.size() == 64
		&& fingerprint.find_first_not_of(L"0123456789abcdefABCDEF") == std::wstring::npos;
}

size_t RelayIndex(const std::wstring &address)
{
	for (size_t index = 0; index < rd::RELAY_PRESETS.size(); ++index)
	{
		if (address == rd::RELAY_PRESETS[index].m_address)
			return index;
	}
	return CUSTOM_RELAY;
}

struct RDRelayCheckResult
{
	UINT m_label = RID_RELAY_UNTESTED;
	unsigned long m_latency = 0;
};

RDRelayCheckResult CheckRelay(const rd::RDConnectionSettings &settings)
{
	rd::RDTlsStream stream;
	std::wstring error;
	if (!stream.connectTo(settings.m_address, settings.m_fingerprint, error, 2500))
		return {static_cast<UINT>(error.compare(0, 3, L"TLS") == 0 ? RID_RELAY_TLS_ERROR : RID_RELAY_UNREACHABLE), 0};

	stream.setReadTimeout(2500);
	std::string response;
	const auto start = std::chrono::steady_clock::now();
	// Pairing codes contain only digits. This command checks the API Key without joining a share.
	if (!stream.writeLine("RD1 JOIN " + rd::ToUtf8(settings.m_apiKey) + " -") || !stream.readLine(response))
		return {RID_RELAY_UNREACHABLE, 0};
	if (response == "ERR key")
		return {RID_RELAY_KEY_ERROR, 0};
	if (response != "ERR code")
		return {static_cast<UINT>(response == "ERR rate" ? RID_RATE_LIMIT : RID_RELAY_UNREACHABLE), 0};

	const auto elapsed = std::chrono::steady_clock::now() - start;
	const auto milliseconds = std::chrono::ceil<std::chrono::milliseconds>(elapsed).count();
	return {RID_RELAY_REACHABLE, static_cast<unsigned long>(milliseconds)};
}

struct RDRelayRow
{
	rd::RDConnectionSettings m_settings;
	RDRelayCheckResult m_result;
	std::future<RDRelayCheckResult> m_check;
	unsigned int m_revision = 0;
	unsigned int m_checkRevision = 0;
};

struct RDSessionEvent
{
	unsigned int m_generation;
	std::wstring m_data;
};

std::wstring SelectFile(HWND parent, const std::wstring &name = {})
{
	std::array<wchar_t, 32768> path{};
	std::copy_n(name.begin(), std::min(name.size(), path.size() - 1), path.begin());
	OPENFILENAMEW dialog{};
	dialog.lStructSize = sizeof(dialog);
	dialog.hwndOwner = parent;
	dialog.lpstrFile = path.data();
	dialog.nMaxFile = static_cast<DWORD>(path.size());
	dialog.Flags = OFN_EXPLORER | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST;
	if (name.empty())
	{
		dialog.lpstrTitle = L"选择要发送的文件";
		dialog.Flags |= OFN_FILEMUSTEXIST;
		return GetOpenFileNameW(&dialog) ? std::wstring(path.data()) : std::wstring{};
	}
	dialog.lpstrTitle = L"选择接收文件的保存位置";
	return GetSaveFileNameW(&dialog) ? std::wstring(path.data()) : std::wstring{};
}

bool IsReservedDeviceName(const std::wstring &name)
{
	const auto stem = Trim(name.substr(0, name.find(L'.')));
	constexpr const wchar_t *reserved[]{L"CON", L"PRN", L"AUX", L"NUL", L"CONIN$", L"CONOUT$"};
	for (const auto device : reserved)
	{
		if (CompareStringOrdinal(stem.c_str(), -1, device, -1, TRUE) == CSTR_EQUAL)
			return true;
	}
	return stem.size() == 4 && (CompareStringOrdinal(stem.c_str(), 3, L"COM", 3, TRUE) == CSTR_EQUAL
		|| CompareStringOrdinal(stem.c_str(), 3, L"LPT", 3, TRUE) == CSTR_EQUAL)
		&& std::wstring_view(L"0123456789\u00b9\u00b2\u00b3").find(stem.back()) != std::wstring_view::npos;
}

std::wstring DesktopFilePath(const std::wstring &name)
{
	wchar_t desktop[MAX_PATH]{};
	if (name.empty() || name.back() == L'.' || name.back() == L' ' || IsReservedDeviceName(name)
		|| FAILED(SHGetFolderPathW(nullptr, CSIDL_DESKTOPDIRECTORY | CSIDL_FLAG_CREATE, nullptr,
			SHGFP_TYPE_CURRENT, desktop)))
		return {};
	const auto directory = std::wstring(desktop) + L"\\";
	const auto dot = name.find_last_of(L'.');
	const auto stem = dot && dot != std::wstring::npos ? name.substr(0, dot) : name;
	const auto extension = name.substr(stem.size());
	for (unsigned int index = 0; index < 1000; ++index)
	{
		const auto uniqueName = index ? stem + L" (" + std::to_wstring(index) + L")" + extension : name;
		if (uniqueName.size() > 255)
			return {};
		const auto path = directory + uniqueName;
		if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
			return GetLastError() == ERROR_FILE_NOT_FOUND ? path : std::wstring{};
	}
	return {};
}

std::wstring StatusCode(HRESULT result)
{
	wchar_t status[12]{};
	swprintf_s(status, L"0x%08lx", static_cast<unsigned long>(result));
	return status;
}

LRESULT CALLBACK ButtonHover(HWND window, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR id, DWORD_PTR hot)
{
	if (message == WM_ERASEBKGND)
		return 1;

	bool over = hot != 0;
	if (message == WM_MOUSEMOVE)
	{
		RECT client{};
		GetClientRect(window, &client);
		const POINT mouse{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
		over = IsWindowEnabled(window) && PtInRect(&client, mouse);
		if (over && !hot)
		{
			TRACKMOUSEEVENT event{sizeof(event), TME_LEAVE, window, 0};
			over = TrackMouseEvent(&event) != FALSE;
		}
	}
	else if (message == WM_MOUSELEAVE || (message == WM_SHOWWINDOW && !wParam) || (message == WM_ENABLE && !wParam))
	{
		over = false;
	}
	if (over != (hot != 0))
	{
		SetWindowSubclass(window, ButtonHover, id, over);
		InvalidateRect(window, nullptr, FALSE);
	}
	return DefSubclassProc(window, message, wParam, lParam);
}

void SetLabel(HWND control, UINT id)
{
	SetWindowTextW(control, Text(id).c_str());
}

void ConfigureDrawing(Gdiplus::Graphics &graphics, float scale)
{
	graphics.ScaleTransform(scale, scale);
	graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
	graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
	graphics.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
}

void PaintBuffered(HDC target, const RECT &area, const std::function<void(HDC)> &paint)
{
	const auto width = area.right - area.left;
	const auto height = area.bottom - area.top;
	if (width <= 0 || height <= 0)
		return;

	const auto buffer = CreateCompatibleDC(target);
	const auto bitmap = buffer ? CreateCompatibleBitmap(target, width, height) : nullptr;
	const auto previous = bitmap ? SelectObject(buffer, bitmap) : nullptr;
	if (previous)
	{
		SetViewportOrgEx(buffer, -area.left, -area.top, nullptr);
		paint(buffer);
		BitBlt(target, area.left, area.top, width, height, buffer, area.left, area.top, SRCCOPY);
		SelectObject(buffer, previous);
	}
	else
	{
		paint(target);
	}
	if (bitmap)
		DeleteObject(bitmap);
	if (buffer)
		DeleteDC(buffer);
}

class RDActiveXModule final : public ATL::CAtlModuleT<RDActiveXModule>
{
};

class RDApplication
{
public:
	RDApplication() = default;
	int run(HINSTANCE instance, int showCommand, const std::wstring &session, const std::wstring &code);

private:
	RDApplication(const RDApplication &) = delete;
	RDApplication &operator=(const RDApplication &) = delete;
	static LRESULT CALLBACK WindowProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
	int pixels(int value) const;
	void redraw() const;
	bool createControls();
	HWND addButton(RDControlId id, UINT label, int x, int y, int width, int height);
	HWND addEdit(RDControlId id, int y, int width, UINT hint, DWORD style = 0);
	HWND addPairingCode();
	HWND addPermission(RDControlId id, UINT label, bool checked);
	void openScreen(bool settings);
	void layoutScreen();
	int screenHeight() const;
	void showFeedback(const std::wstring &text, bool error = false);
	void saveSettings();
	void showRelayDraft();
	rd::RDConnectionSettings relayDraft() const;
	void selectRelay();
	void startRelayCheck(size_t index);
	void startRelayCheck(RDRelayRow &row, const rd::RDConnectionSettings &settings);
	void refreshHomeRelay();
	void pollRelayChecks();
	void drawRelayRow(const DRAWITEMSTRUCT &item) const;
	void confirmRelayCertificate(const std::wstring &fingerprint);
	void primaryAction();
	void stop();
	void receiveTransport(LPARAM lParam);
	void receiveScreen(WPARAM wParam, LPARAM lParam);
	void copyCode();
	void showSessionTools();
	void openTerminal();
	void updateRemoteExecution();
	bool setClipboardSharing(bool enabled);
	void updateDirectAllowed();
	void announceRemoteExecution() const;
	void pollAutomation();
	void receiveCli(char action, std::string_view data);
	void receiveRemoteAction(char action, std::string_view data);
	void startRemoteCommand(bool interactive, const std::wstring &command);
	bool sendRemoteAction(char action, std::string_view data) const;
	bool sendRemoteChunks(char action, std::string_view data) const;
	void reportDisplay(std::string_view coordinates);
	void resetTerminal();
	std::string cliStatus() const;
	void handleFullscreenFile(HWND viewer);
	void startFileTransfer();
	bool sendFile(const std::wstring &path, rd::RDFileDestination destination);
	bool canDropFile() const;
	HWND sessionDialogOwner() const;
	void postSession(std::wstring_view data);
	void receiveSession(const RDSessionEvent &event);
	bool sendSession(std::wstring_view data) const;
	void updateClipboard();
	void applyClipboard();
	bool canShareClipboard() const;
	void acceptFile(const rd::RDFileOffer &offer);
	void receiveFile(const rd::RDFileOffer &offer, const std::wstring &path);
	void updateFileProgress();
	void updateButtons();
	void command(WPARAM wParam);
	void drawFooter(Gdiplus::Graphics &graphics) const;
	void drawForm(Gdiplus::Graphics &graphics) const;
	void drawField(Gdiplus::Graphics &graphics, int y, int width, bool focused) const;
	void drawButton(const DRAWITEMSTRUCT &item) const;
	void paint() const;

	HINSTANCE m_instance = nullptr;
	HWND m_window = nullptr;
	HWND m_code = nullptr;
	HWND m_primary = nullptr;
	HWND m_settingsButton = nullptr;
	HWND m_relayPreset = nullptr;
	HWND m_testRelay = nullptr;
	HWND m_address = nullptr;
	HWND m_key = nullptr;
	HWND m_fingerprint = nullptr;
	HWND m_transport = nullptr;
	HWND m_advanced = nullptr;
	HWND m_save = nullptr;
	HWND m_back = nullptr;
	HWND m_copy = nullptr;
	HWND m_sessionTools = nullptr;
	HWND m_terminalButton = nullptr;
	HWND m_remoteExecutionCheck = nullptr;
	HWND m_clipboardCheck = nullptr;
	HWND m_directCheck = nullptr;
	HFONT m_editFont = nullptr;
	HFONT m_codeFont = nullptr;
	std::vector<HWND> m_permissions;
	float m_scale = 1;
	bool m_settingsOpen = false;
	bool m_advancedOpen = false;
	bool m_feedbackError = false;
	bool m_active = false;
	bool m_loadingRelay = false;
	unsigned int m_generation = 0;
	unsigned int m_viewers = 0;
	unsigned int m_sessionPeer = 0;
	DWORD m_clipboardSequence = 0;
	bool m_listeningClipboard = false;
	bool m_sessionReady = false;
	bool m_clipboardEnabled = true;
	bool m_allowDirect = true;
	bool m_remoteClipboard = false;
	bool m_receivingClipboard = false;
	bool m_promptingForFile = false;
	bool m_peerDesktopDrop = false;
	bool m_registeredFileDrop = false;
	bool m_headless = false;
	bool m_remoteActions = false;
	bool m_allowRemoteExecution = true;
	bool m_receivingCommand = false;
	bool m_cliTerminal = false;
	bool m_cliTerminalReady = false;
	bool m_cliActionPending = false;
	bool m_cliQuit = false;
	ULONGLONG m_cliExpires = 0;
	std::wstring m_cliId;
	std::wstring m_cliReceivePath;
	std::string m_cliFailure;
	std::string m_commandBytes;
	rd::RDCliServer m_cli;
	rd::RDTerminal m_terminal;
	std::wstring m_clipboardBuffer;
	std::wstring m_sessionCode;
	std::unique_ptr<rd::RDFileTransfer> m_file;
	rd::RDConnectionSettings m_settings;
	size_t m_relayIndex = CUSTOM_RELAY;
	std::array<RDRelayRow, CUSTOM_RELAY + 1> m_relays;
	RDRelayRow m_homeRelay;
	std::wstring m_feedback;
	std::unique_ptr<rd::RDConnection> m_connection;
	std::unique_ptr<rd::RDScreenHost> m_sharer;
	std::unique_ptr<rd::RDScreenViewer> m_viewer;
	std::wstring m_viewerConnectionDetails;
	bool m_directConnection = false;
};

int RDApplication::pixels(int value) const
{
	return static_cast<int>(std::lround(static_cast<float>(value) * m_scale));
}

void RDApplication::redraw() const
{
	InvalidateRect(m_window, nullptr, FALSE);
}

HWND RDApplication::addButton(RDControlId id, UINT label, int x, int y, int width, int height)
{
	HWND button = CreateWindowExW(0, L"BUTTON", Text(label).c_str(), WS_CHILD | BS_OWNERDRAW | WS_TABSTOP,
		pixels(x), pixels(y), pixels(width), pixels(height),
		m_window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), m_instance, nullptr);
	if (button)
		SetWindowSubclass(button, ButtonHover, BUTTON_SUBCLASS_ID, 0);
	return button;
}

HWND RDApplication::addEdit(RDControlId id, int y, int width, UINT hint, DWORD style)
{
	HWND edit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_TABSTOP | ES_AUTOHSCROLL | style,
		pixels(FORM_X + 11), pixels(y + 9), pixels(width - 22), pixels(21), m_window,
		reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), m_instance, nullptr);
	if (edit)
	{
		SendMessageW(edit, WM_SETFONT, reinterpret_cast<WPARAM>(m_editFont), FALSE);
		SendMessageW(edit, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(0, 0));
		SendMessageW(edit, EM_SETLIMITTEXT, 512, 0);
		if (hint)
			SendMessageW(edit, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(Text(hint).c_str()));
	}
	return edit;
}

HWND RDApplication::addPairingCode()
{
	constexpr DWORD style = WS_CHILD | WS_TABSTOP | ES_AUTOHSCROLL | ES_CENTER | (IS_HOST ? ES_READONLY : 0);
	HWND edit = CreateWindowExW(0, L"EDIT", L"", style,
		pixels(FORM_X + 12), pixels(PAIR_CODE_Y + 10), pixels(PAIR_CODE_WIDTH - 24), pixels(44), m_window,
		reinterpret_cast<HMENU>(static_cast<INT_PTR>(PairCodeId)), m_instance, nullptr);
	if (edit)
	{
		SendMessageW(edit, WM_SETFONT, reinterpret_cast<WPARAM>(m_codeFont), FALSE);
		SendMessageW(edit, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(0, 0));
		SendMessageW(edit, EM_SETLIMITTEXT, 64, 0);
	}
	return edit;
}

HWND RDApplication::addPermission(RDControlId id, UINT label, bool checked)
{
	const auto index = static_cast<int>(m_permissions.size());
	const int x = FORM_X + (index % PERMISSION_COLUMNS) * (PERMISSION_WIDTH + PERMISSION_GAP);
	const int y = PERMISSIONS_Y + (index / PERMISSION_COLUMNS) * PERMISSION_ROW_HEIGHT;
	HWND control = CreateWindowExW(0, L"BUTTON", Text(label).c_str(), WS_CHILD | WS_TABSTOP | BS_AUTOCHECKBOX,
		pixels(x), pixels(y), pixels(PERMISSION_WIDTH), pixels(SHARE_ACTION_HEIGHT), m_window,
		reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), m_instance, nullptr);
	if (control)
	{
		SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(m_editFont), FALSE);
		SendMessageW(control, BM_SETCHECK, checked ? BST_CHECKED : BST_UNCHECKED, 0);
		m_permissions.push_back(control);
	}
	return control;
}

bool RDApplication::createControls()
{
	m_editFont = CreateFontW(-pixels(15), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
		OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
	m_codeFont = CreateFontW(-pixels(33), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
		OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, FIXED_PITCH, L"Consolas");
	m_code = addPairingCode();
	if (IS_HOST)
		m_copy = addButton(CopyButtonId, RID_COPY, PAIR_ACTION_X, PAIR_ACTION_Y, COPY_WIDTH, 40);
	m_primary = addButton(ConnectButtonId, IS_HOST ? RID_SHARE : RID_CONNECT,
		IS_HOST ? ACTION_X : PAIR_ACTION_X, PAIR_ACTION_Y, ACTION_WIDTH, 40);
	m_relayPreset = CreateWindowExW(0, L"COMBOBOX", nullptr,
		WS_CHILD | WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS,
		pixels(FORM_X), pixels(PRESET_Y), pixels(FORM_WIDTH - ACTION_WIDTH - 12), pixels(172), m_window,
		reinterpret_cast<HMENU>(static_cast<INT_PTR>(RelayPresetId)), m_instance, nullptr);
	if (m_relayPreset)
	{
		SendMessageW(m_relayPreset, WM_SETFONT, reinterpret_cast<WPARAM>(m_editFont), FALSE);
		SendMessageW(m_relayPreset, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), pixels(PRESET_HEIGHT - 6));
		SendMessageW(m_relayPreset, CB_SETITEMHEIGHT, 0, pixels(PRESET_HEIGHT));
		for (UINT label : RELAY_LABELS)
			SendMessageW(m_relayPreset, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(Text(label).c_str()));
	}
	m_testRelay = addButton(TestRelayButtonId, RID_RELAY_TEST, ACTION_X, PRESET_Y, ACTION_WIDTH, PRESET_HEIGHT);
	m_address = addEdit(RelayAddressId, ADDRESS_Y, FORM_WIDTH, RID_ADDRESS_ENTRY);
	m_key = addEdit(ApiKeyId, KEY_Y, FORM_WIDTH, 0, ES_PASSWORD);
	m_fingerprint = addEdit(FingerprintId, FINGERPRINT_Y, FORM_WIDTH, RID_TLS_FINGERPRINT_HINT);
	if (IS_HOST)
	{
		m_sessionTools = addButton(SessionToolsButtonId, RID_SESSION_TOOLS, ACTION_X, SHARE_ACTION_Y,
			ACTION_WIDTH, SHARE_ACTION_HEIGHT);
		m_remoteExecutionCheck = addPermission(AllowRemoteExecutionId, RID_ALLOW_REMOTE_EXECUTION,
			m_allowRemoteExecution);
		m_clipboardCheck = addPermission(ShareClipboardId, RID_SHARE_CLIPBOARD, m_clipboardEnabled);
	}
	else
	{
		m_terminalButton = addButton(TerminalButtonId, RID_REMOTE_TERMINAL, PAIR_ACTION_X, SHARE_ACTION_Y,
			150, SHARE_ACTION_HEIGHT);
		m_transport = CreateWindowExW(0, L"COMBOBOX", nullptr, WS_CHILD | WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST,
			pixels(FORM_X), pixels(TRANSPORT_Y), pixels(FORM_WIDTH), pixels(122), m_window,
			reinterpret_cast<HMENU>(static_cast<INT_PTR>(TransportId)), m_instance, nullptr);
		if (m_transport)
		{
			SendMessageW(m_transport, WM_SETFONT, reinterpret_cast<WPARAM>(m_editFont), FALSE);
			for (UINT label : {RID_TRANSPORT_AUTO, RID_TRANSPORT_TCP, RID_TRANSPORT_KCP})
				SendMessageW(m_transport, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(Text(label).c_str()));
		}
	}
	m_directCheck = addPermission(AllowDirectId, RID_ALLOW_DIRECT, m_allowDirect);
	const int footerButtonY = HOME_HEIGHT - FOOTER_BUTTON_INSET;
	m_advanced = addButton(AdvancedButtonId, RID_ADVANCED, FORM_X, footerButtonY, 112, FOOTER_BUTTON_HEIGHT);
	m_back = addButton(BackButtonId, RID_BACK, ACTION_X - 91, footerButtonY, 80, FOOTER_BUTTON_HEIGHT);
	m_save = addButton(SaveButtonId, RID_SAVE, ACTION_X, footerButtonY, ACTION_WIDTH, FOOTER_BUTTON_HEIGHT);
	m_settingsButton = addButton(SettingsButtonId, RID_SETTINGS, ACTION_X, footerButtonY,
		ACTION_WIDTH, FOOTER_BUTTON_HEIGHT);
	if (!m_editFont || !m_codeFont || !m_code || !m_primary || !m_settingsButton || !m_address || !m_key || !m_save
		|| !m_back || !m_fingerprint || !m_advanced || !m_relayPreset || !m_testRelay || !m_directCheck
		|| (IS_HOST && (!m_copy || !m_sessionTools || !m_remoteExecutionCheck || !m_clipboardCheck))
		|| (!IS_HOST && (!m_transport || !m_terminalButton)))
		return false;
	m_listeningClipboard = AddClipboardFormatListener(m_window) != FALSE;
	openScreen(false);
	return true;
}

void RDApplication::openScreen(bool settings)
{
	m_settingsOpen = settings;
	m_advancedOpen = false;
	m_feedback.clear();
	if (settings)
	{
		m_relayIndex = RelayIndex(m_settings.m_address);
		for (size_t index = 0; index < m_relays.size(); ++index)
		{
			auto &row = m_relays[index];
			row.m_settings = index == CUSTOM_RELAY ? rd::LoadCustomRelay(IS_HOST)
				: rd::LoadRelayPreset(rd::RELAY_PRESETS[index]);
			row.m_settings.m_transport = m_settings.m_transport;
			if (index == m_relayIndex && (!m_settings.m_apiKey.empty() || index == CUSTOM_RELAY))
				row.m_settings = m_settings;
			++row.m_revision;
			row.m_result = {};
		}
		SendMessageW(m_relayPreset, CB_SETCURSEL, m_relayIndex, 0);
		showRelayDraft();
		for (size_t index = 0; index < m_relays.size(); ++index)
			startRelayCheck(index);
	}
	else
	{
		refreshHomeRelay();
	}
	layoutScreen();
	SetFocus(settings ? m_relayPreset : IS_HOST ? m_primary : m_code);
}

int RDApplication::screenHeight() const
{
	if (m_settingsOpen)
		return m_advancedOpen ? SETTINGS_HEIGHT : BASIC_SETTINGS_HEIGHT;
	const int extraRows = m_permissions.empty() ? 0 : (static_cast<int>(m_permissions.size()) - 1) / PERMISSION_COLUMNS;
	return HOME_HEIGHT + extraRows * PERMISSION_ROW_HEIGHT;
}

void RDApplication::layoutScreen()
{
	for (HWND control : {m_primary, m_settingsButton})
		ShowWindow(control, m_settingsOpen ? SW_HIDE : SW_SHOW);
	for (HWND control : {m_relayPreset, m_testRelay, m_address, m_key, m_advanced, m_save, m_back})
		ShowWindow(control, m_settingsOpen ? SW_SHOW : SW_HIDE);
	ShowWindow(m_fingerprint, m_advancedOpen ? SW_SHOW : SW_HIDE);
	if (m_transport)
		ShowWindow(m_transport, m_advancedOpen ? SW_SHOW : SW_HIDE);
	SetLabel(m_advanced, m_advancedOpen ? RID_ADVANCED_HIDE : RID_ADVANCED);
	const int footerButtonY = screenHeight() - FOOTER_BUTTON_INSET;
	for (HWND control : {m_settingsButton, m_save})
		MoveWindow(control, pixels(ACTION_X), pixels(footerButtonY),
			pixels(ACTION_WIDTH), pixels(FOOTER_BUTTON_HEIGHT), TRUE);
	MoveWindow(m_back, pixels(ACTION_X - 91), pixels(footerButtonY),
		pixels(80), pixels(FOOTER_BUTTON_HEIGHT), TRUE);
	MoveWindow(m_advanced, pixels(FORM_X), pixels(footerButtonY),
		pixels(112), pixels(FOOTER_BUTTON_HEIGHT), TRUE);
	RECT size{0, 0, pixels(WINDOW_WIDTH), pixels(screenHeight())};
	AdjustWindowRectEx(&size, static_cast<DWORD>(GetWindowLongPtrW(m_window, GWL_STYLE)), FALSE,
		static_cast<DWORD>(GetWindowLongPtrW(m_window, GWL_EXSTYLE)));
	RECT position{};
	RECT work{};
	GetWindowRect(m_window, &position);
	SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
	const int top = std::max(work.top, std::min(position.top, work.bottom - (size.bottom - size.top)));
	SetWindowPos(m_window, nullptr, position.left, top, size.right - size.left, size.bottom - size.top,
		SWP_NOZORDER | SWP_NOACTIVATE);
	updateButtons();
	redraw();
}

void RDApplication::showFeedback(const std::wstring &text, bool error)
{
	if (m_headless && !m_connection && !m_cliQuit)
	{
		m_cliFailure = rd::ToUtf8(text);
		m_cliExpires = GetTickCount64() + 15000;
	}
	m_feedback = text;
	m_feedbackError = error;
	redraw();
}

void RDApplication::showRelayDraft()
{
	m_loadingRelay = true;
	const auto &settings = m_relays[m_relayIndex].m_settings;
	const bool locked = rd::IS_PUBLIC_BETA && m_relayIndex != CUSTOM_RELAY;
	SendMessageW(m_address, EM_SETREADONLY, m_relayIndex != CUSTOM_RELAY, 0);
	SendMessageW(m_key, EM_SETREADONLY, locked, 0);
	SendMessageW(m_fingerprint, EM_SETREADONLY, locked, 0);
	SetWindowTextW(m_address, settings.m_address.c_str());
	SetWindowTextW(m_key, settings.m_apiKey.c_str());
	const auto *defaultFingerprint = rd::DefaultRelayFingerprint(settings.m_address);
	const bool usesDefault = CompareStringOrdinal(settings.m_fingerprint.c_str(), -1, defaultFingerprint, -1, TRUE)
		== CSTR_EQUAL;
	SetWindowTextW(m_fingerprint, usesDefault ? L"" : settings.m_fingerprint.c_str());
	const auto hint = *defaultFingerprint ? RID_TLS_PRESET_FINGERPRINT_HINT : RID_TLS_FINGERPRINT_HINT;
	SendMessageW(m_fingerprint, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(Text(hint).c_str()));
	if (m_transport)
		SendMessageW(m_transport, CB_SETCURSEL, static_cast<WPARAM>(settings.m_transport), 0);
	m_loadingRelay = false;
}

rd::RDConnectionSettings RDApplication::relayDraft() const
{
	auto settings = m_relays[m_relayIndex].m_settings;
	if (!rd::IS_PUBLIC_BETA || m_relayIndex == CUSTOM_RELAY)
	{
		settings.m_address = Trim(ReadEdit(m_address));
		settings.m_apiKey = Trim(ReadEdit(m_key));
		auto fingerprint = NormalizeFingerprint(ReadEdit(m_fingerprint));
		if (settings.m_address.empty() || (settings.m_address != m_relays[m_relayIndex].m_settings.m_address
			&& CompareStringOrdinal(fingerprint.c_str(), -1, settings.m_fingerprint.c_str(), -1, TRUE) == CSTR_EQUAL))
			fingerprint.clear();
		if (fingerprint.empty())
			fingerprint = rd::DefaultRelayFingerprint(settings.m_address);
		settings.m_fingerprint = std::move(fingerprint);
	}
	if (m_transport)
	{
		const auto selection = SendMessageW(m_transport, CB_GETCURSEL, 0, 0);
		if (selection != CB_ERR)
			settings.m_transport = static_cast<rd::RDTransportPreference>(selection);
	}
	return settings;
}

void RDApplication::selectRelay()
{
	const auto selection = SendMessageW(m_relayPreset, CB_GETCURSEL, 0, 0);
	if (selection == CB_ERR || static_cast<size_t>(selection) == m_relayIndex)
		return;
	m_relays[m_relayIndex].m_settings = relayDraft();
	m_relayIndex = static_cast<size_t>(selection);
	m_feedback.clear();
	showRelayDraft();
	redraw();
}

void RDApplication::startRelayCheck(size_t index)
{
	auto &row = m_relays[index];
	startRelayCheck(row, index == m_relayIndex ? relayDraft() : row.m_settings);
	InvalidateRect(m_relayPreset, nullptr, TRUE);
}

void RDApplication::startRelayCheck(RDRelayRow &row, const rd::RDConnectionSettings &settings)
{
	if (row.m_check.valid())
		return;
	if (settings.m_address.empty() || settings.m_apiKey.empty())
		row.m_result = {RID_RELAY_KEY_REQUIRED, 0};
	else if (settings.m_apiKey.find_first_of(L" \t\r\n") != std::wstring::npos)
		row.m_result = {RID_RELAY_KEY_ERROR, 0};
	else if (!settings.m_fingerprint.empty() && !IsValidFingerprint(settings.m_fingerprint))
		row.m_result = {RID_RELAY_TLS_ERROR, 0};
	else
	{
		row.m_checkRevision = row.m_revision;
		row.m_result = {RID_RELAY_TESTING, 0};
		row.m_check = std::async(std::launch::async, CheckRelay, settings);
		SetTimer(m_window, RELAY_CHECK_TIMER, 100, nullptr);
	}
}

void RDApplication::refreshHomeRelay()
{
	if (m_headless)
		return;
	auto &row = m_homeRelay;
	if (row.m_settings.m_address == m_settings.m_address && row.m_settings.m_apiKey == m_settings.m_apiKey
		&& row.m_settings.m_fingerprint == m_settings.m_fingerprint)
		return;
	row.m_settings = m_settings;
	++row.m_revision;
	row.m_result = {RID_RELAY_TESTING, 0};
	startRelayCheck(row, row.m_settings);
}

void RDApplication::pollRelayChecks()
{
	bool pending = false;
	auto &home = m_homeRelay;
	if (home.m_check.valid())
	{
		if (home.m_check.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready)
		{
			const auto result = home.m_check.get();
			if (home.m_checkRevision == home.m_revision)
				home.m_result = result;
			else
				startRelayCheck(home, home.m_settings);
			if (!m_settingsOpen)
			{
				const RECT footer{0, pixels(screenHeight() - FOOTER_HEIGHT), pixels(WINDOW_WIDTH), pixels(screenHeight())};
				InvalidateRect(m_window, &footer, FALSE);
			}
		}
		pending = home.m_check.valid();
	}
	for (size_t index = 0; index < m_relays.size(); ++index)
	{
		auto &row = m_relays[index];
		if (!row.m_check.valid())
			continue;
		if (row.m_check.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready)
		{
			pending = true;
			continue;
		}
		const auto result = row.m_check.get();
		if (row.m_checkRevision == row.m_revision)
			row.m_result = result;
		else if (m_settingsOpen)
		{
			startRelayCheck(index);
			pending = pending || row.m_check.valid();
		}
	}
	if (!pending)
		KillTimer(m_window, RELAY_CHECK_TIMER);
	InvalidateRect(m_relayPreset, nullptr, TRUE);
	COMBOBOXINFO combo{sizeof(combo)};
	if (GetComboBoxInfo(m_relayPreset, &combo))
		InvalidateRect(combo.hwndList, nullptr, TRUE);
}

void RDApplication::saveSettings()
{
	auto settings = relayDraft();
	const auto &fingerprint = settings.m_fingerprint;
	if (!fingerprint.empty() && !IsValidFingerprint(fingerprint))
	{
		m_advancedOpen = true;
		layoutScreen();
		SetFocus(m_fingerprint);
		showFeedback(Text(RID_TLS_FINGERPRINT_INVALID), true);
		return;
	}
	if (settings.m_address.empty() != settings.m_apiKey.empty())
	{
		SetFocus(settings.m_address.empty() ? m_address : m_key);
		showFeedback(Text(RID_ENTER_BOTH), true);
		return;
	}
	if (settings.m_apiKey.find_first_of(L" \t\r\n") != std::wstring::npos)
	{
		SetFocus(m_key);
		showFeedback(Text(RID_CONFIG_BAD_KEY), true);
		return;
	}
	const auto &custom = m_relays[CUSTOM_RELAY].m_settings;
	if (rd::IS_PUBLIC_BETA && (settings.m_address.empty() || settings.m_address == rd::WUHAN_RELAY_PRESET.m_address))
	{
		auto preset = rd::LoadRelayPreset(rd::WUHAN_RELAY_PRESET);
		preset.m_transport = settings.m_transport;
		settings = std::move(preset);
	}
	const auto activeIndex = RelayIndex(settings.m_address);
	const bool saved = activeIndex == CUSTOM_RELAY ? rd::SaveCustomRelay(IS_HOST, settings)
		: rd::SaveCustomRelay(IS_HOST, custom)
			&& (rd::IS_PUBLIC_BETA || rd::SaveRelayPreset(rd::RELAY_PRESETS[activeIndex], settings));
	if (!saved || !rd::SavePreferences(IS_HOST, settings))
	{
		showFeedback(Text(RID_CONFIG_SAVE_FAILED), true);
		return;
	}
	m_settings = std::move(settings);
	openScreen(false);
}

void RDApplication::primaryAction()
{
	if (m_connection)
	{
		stop();
		showFeedback(Text(RID_CLOSED));
		return;
	}
	std::wstring code;
	if (!IS_HOST)
	{
		code = ReadEdit(m_code);
		code.erase(std::remove_if(code.begin(), code.end(), [](wchar_t character) {
			return character == L' ' || character == L'\t' || character == L'-';
		}), code.end());
		if (!rd::IsPairingCode(code))
		{
			SetFocus(m_code);
			showFeedback(Text(code.empty() ? RID_ENTER_CODE : RID_INVALID_FORMAT), true);
			return;
		}
	}
	if (m_settings.m_address.empty() || m_settings.m_apiKey.empty())
	{
		showFeedback(Text(RID_ENTER_SETTINGS), true);
		return;
	}
	if (!IS_HOST)
		SetWindowTextW(m_code, FormatPairingCode(code).c_str());
	std::wstring invitation;
	std::wstring listenAddress;
	unsigned short port = 0;
	if (IS_HOST)
	{
		m_sharer = std::make_unique<rd::RDScreenHost>();
		m_sharer->setSessionReceiver([this](std::wstring_view data) { postSession(data); });
		const HRESULT result = m_sharer->start(m_window, invitation, listenAddress, port);
		if (FAILED(result))
		{
			m_sharer.reset();
			showFeedback(Text(RID_SCREEN_FAILED) + L" (" + StatusCode(result) + L")", true);
			return;
		}
	}
	m_sessionCode = code;
	m_allowDirect = rd::LoadDirectAllowed(IS_HOST);
	SendMessageW(m_directCheck, BM_SETCHECK, m_allowDirect ? BST_CHECKED : BST_UNCHECKED, 0);
	m_connection = std::make_unique<rd::RDConnection>(m_window, ++m_generation, m_settings, m_allowDirect);
	if (IS_HOST)
		m_connection->registerShare(invitation, listenAddress, port);
	else
		m_connection->joinShare(code);
	showFeedback(Text(IS_HOST ? RID_REGISTERING : RID_CONNECTING));
	updateButtons();
}

void RDApplication::stop()
{
	++m_generation;
	++m_sessionPeer;
	KillTimer(m_window, FILE_PROGRESS_TIMER);
	KillTimer(m_window, COPY_FEEDBACK_TIMER);
	if (m_copy)
		SetLabel(m_copy, RID_COPY);
	m_file.reset();
	m_sessionCode.clear();
	m_sessionReady = false;
	m_peerDesktopDrop = false;
	m_registeredFileDrop = false;
	m_remoteActions = false;
	m_directConnection = false;
	if (!IS_HOST)
		m_allowRemoteExecution = true;
	m_cliReceivePath.clear();
	resetTerminal();
	if (m_cliActionPending)
		m_cli.send('F', "session_disconnected");
	m_cliActionPending = false;
	if (!IS_HOST)
		m_clipboardEnabled = true;
	m_remoteClipboard = false;
	m_receivingClipboard = false;
	m_clipboardBuffer.clear();
	m_viewer.reset();
	if (m_connection)
		m_connection->cancel();
	m_sharer.reset();
	m_connection.reset();
	m_active = false;
	m_viewers = 0;
	if (IS_HOST)
		SetWindowTextW(m_code, L"");
	updateButtons();
}

void RDApplication::confirmRelayCertificate(const std::wstring &fingerprint)
{
	std::wstring formatted;
	for (size_t index = 0; index < fingerprint.size(); index += 2)
	{
		if (index != 0)
			formatted += index % 32 == 0 ? L'\n' : L':';
		formatted.append(fingerprint, index, 2);
	}
	const auto title = Text(RID_TLS_CONFIRM_TITLE);
	const auto content = m_settings.m_address + L"\n\n" + Text(RID_TLS_FINGERPRINT) + L"\n" + formatted
		+ L"\n\n" + Text(RID_TLS_CONFIRM_BODY);
	const auto trust = Text(RID_TLS_TRUST_CONTINUE);
	constexpr int trustButtonId = 100;
	const TASKDIALOG_BUTTON trustButton{trustButtonId, trust.c_str()};
	TASKDIALOGCONFIG dialog{};
	dialog.cbSize = sizeof(dialog);
	dialog.hwndParent = m_window;
	dialog.dwFlags = TDF_POSITION_RELATIVE_TO_WINDOW;
	dialog.dwCommonButtons = TDCBF_CANCEL_BUTTON;
	dialog.pszWindowTitle = title.c_str();
	dialog.pszMainInstruction = title.c_str();
	dialog.pszMainIcon = TD_WARNING_ICON;
	dialog.pszContent = content.c_str();
	dialog.cButtons = 1;
	dialog.pButtons = &trustButton;
	dialog.nDefaultButton = IDCANCEL;
	dialog.cxWidth = 330;
	int choice = IDCANCEL;
	if (FAILED(TaskDialogIndirect(&dialog, &choice, nullptr, nullptr)) || choice != trustButtonId)
	{
		showFeedback(Text(RID_TLS_UNTRUSTED), true);
		return;
	}

	auto settings = m_settings;
	settings.m_fingerprint = fingerprint;
	const auto index = RelayIndex(settings.m_address);
	const bool savedPreset = index == CUSTOM_RELAY || rd::SaveRelayPreset(rd::RELAY_PRESETS[index], settings);
	if (!savedPreset || !rd::SavePreferences(IS_HOST, settings))
	{
		showFeedback(Text(RID_CONFIG_SAVE_FAILED), true);
		return;
	}
	m_settings = std::move(settings);
	refreshHomeRelay();
	primaryAction();
}

void RDApplication::receiveTransport(LPARAM lParam)
{
	const std::unique_ptr<rd::RDTransportEvent> event(reinterpret_cast<rd::RDTransportEvent *>(lParam));
	if (event->m_generation != m_generation)
		return;
	switch (event->m_state)
	{
	case rd::RDTransportState::TryingDirect:
		showFeedback(Text(RID_TRYING_DIRECT));
		break;
	case rd::RDTransportState::Registered:
		m_sessionCode = event->m_value;
		SetWindowTextW(m_code, FormatPairingCode(m_sessionCode).c_str());
		m_active = true;
		showFeedback(Text(RID_WAITING_VIEWERS));
		updateButtons();
		break;
	case rd::RDTransportState::ViewerReady:
	{
		const wchar_t *protocol = event->m_transport == rd::RDTransport::Kcp ? L"KCP (UDP)" : L"TCP";
		m_directConnection = event->m_direct;
		const auto route = Text(m_directConnection ? RID_VIEWER_DIRECT : RID_VIEWER_RELAY);
		m_viewerConnectionDetails = L"   |   " + route + L" · " + protocol;
		if (!m_directConnection)
			m_viewerConnectionDetails += L"   |   " + m_settings.m_address;
		m_viewer = std::make_unique<rd::RDScreenViewer>();
		m_viewer->setSessionReceiver([this](std::wstring_view data) { postSession(data); });
		const HRESULT result = m_viewer->open(m_window, m_instance, Text(RID_VIEWER_TITLE), event->m_value,
			Text(RID_VIEWER_CONNECTING) + m_viewerConnectionDetails, !m_headless);
		if (FAILED(result))
		{
			stop();
			showFeedback(Text(RID_SCREEN_FAILED) + L" (" + StatusCode(result) + L")", true);
		}
		else
		{
			const auto generation = m_generation;
			m_registeredFileDrop = m_viewer->registerFileDrop(
				[this, generation] { return generation == m_generation && canDropFile(); },
				[this, generation](const std::wstring &path) {
					return generation == m_generation && canDropFile()
						&& sendFile(path, rd::RDFileDestination::Desktop);
				});
			const auto shortProtocol = event->m_transport == rd::RDTransport::Kcp ? L"KCP" : L"TCP";
			m_viewer->setFullscreenStatus(route + L" · " + shortProtocol, [this] {
				return m_connection ? m_connection->relayLatencyMilliseconds() : 0;
			});
			showFeedback(Text(RID_OPENING));
		}
		break;
	}
	case rd::RDTransportState::CertificateConfirmation:
		stop();
		if (m_headless)
			showFeedback(Text(RID_TLS_UNTRUSTED) + L" " + event->m_value, true);
		else
			confirmRelayCertificate(event->m_value);
		break;
	case rd::RDTransportState::Failed:
	{
		const auto &reason = event->m_value;
		std::wstring message;
		if (reason == L"key")
			message = Text(RID_INVALID_KEY);
		else if (reason == L"code")
			message = Text(RID_INVALID_CODE);
		else if (reason == L"rate")
			message = Text(RID_RATE_LIMIT);
		else if (reason == L"full")
			message = Text(RID_FULL);
		else if (reason == rd::TLS_UNTRUSTED)
			message = Text(RID_TLS_UNTRUSTED);
		else if (reason == rd::TLS_PIN_MISMATCH)
			message = Text(RID_TLS_MISMATCH);
		else
			message = Text(RID_FAILED) + L" (" + reason + L")";
		stop();
		showFeedback(message, true);
		break;
	}
	case rd::RDTransportState::Ended:
		stop();
		showFeedback(Text(RID_NOT_CONNECTED));
		break;
	}
}

void RDApplication::receiveScreen(WPARAM wParam, LPARAM lParam)
{
	if (!m_connection)
		return;
	if (IS_HOST)
	{
		m_viewers = static_cast<unsigned int>(lParam);
		wchar_t message[80]{};
		swprintf_s(message, Text(RID_VIEWER_COUNT).c_str(), m_viewers);
		showFeedback(m_viewers > 0 ? std::wstring(message) : Text(RID_WAITING_VIEWERS));
		return;
	}
	if (wParam == DISPID_RDPSRAPI_EVENT_ON_VIEWER_CONNECTED)
	{
		m_active = true;
		m_cliExpires = 0;
		if (m_viewer)
			m_viewer->setConnectionInfo(Text(RID_VIEWER_CONNECTED) + m_viewerConnectionDetails);
		showFeedback(Text(RID_CONNECTED));
		updateButtons();
	}
	else if (wParam == rd::SCREEN_CLOSED || wParam == DISPID_RDPSRAPI_EVENT_ON_VIEWER_DISCONNECTED
		|| wParam == DISPID_RDPSRAPI_EVENT_ON_VIEWER_CONNECTFAILED)
	{
		const bool failed = wParam == DISPID_RDPSRAPI_EVENT_ON_VIEWER_CONNECTFAILED;
		stop();
		showFeedback(Text(failed ? RID_SCREEN_FAILED : RID_CLOSED), failed);
	}
}

void RDApplication::copyCode()
{
	const auto &code = m_sessionCode;
	if (code.empty() || !OpenClipboard(m_window))
		return;
	const size_t bytes = (code.size() + 1) * sizeof(wchar_t);
	HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
	void *destination = memory ? GlobalLock(memory) : nullptr;
	if (destination)
	{
		std::memcpy(destination, code.c_str(), bytes);
		GlobalUnlock(memory);
		if (EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, memory))
		{
			memory = nullptr;
			SetLabel(m_copy, RID_COPIED);
			SetTimer(m_window, COPY_FEEDBACK_TIMER, 1400, nullptr);
		}
	}
	if (memory)
		GlobalFree(memory);
	CloseClipboard();
	m_clipboardSequence = GetClipboardSequenceNumber();
}

void RDApplication::postSession(std::wstring_view data)
{
	auto event = std::make_unique<RDSessionEvent>(RDSessionEvent{m_generation, std::wstring(data)});
	if (PostMessageW(m_window, SESSION_DATA_EVENT, 0, reinterpret_cast<LPARAM>(event.get())))
		event.release();
}

bool RDApplication::sendSession(std::wstring_view data) const
{
	return IS_HOST ? m_sharer && m_sharer->sendSessionMessage(data)
		: m_viewer && m_viewer->sendSessionMessage(data);
}

void RDApplication::openTerminal()
{
	if (!m_sessionReady || !m_remoteActions || !m_allowRemoteExecution)
		return;
	if (!m_cli.isOpen())
	{
		m_cliId = rd::NewSessionId();
		if (!m_cli.open(m_cliId))
		{
			showFeedback(Text(RID_TERMINAL_OPEN_FAILED), true);
			return;
		}
	}
	if (!rd::LaunchController(L"--console " + m_cliId))
		showFeedback(Text(RID_TERMINAL_OPEN_FAILED), true);
}

bool RDApplication::sendRemoteAction(char action, std::string_view data) const
{
	const auto frame = rd::EncodeTerminalFrame(action, data);
	return !frame.empty() && sendSession(frame);
}

bool RDApplication::sendRemoteChunks(char action, std::string_view data) const
{
	constexpr size_t chunk = (rd::SESSION_MESSAGE_LIMIT - 2) / 2;
	for (size_t offset = 0; offset < data.size(); offset += chunk)
	{
		if (!sendRemoteAction(action, data.substr(offset, chunk)))
			return false;
	}
	return true;
}

void RDApplication::resetTerminal()
{
	m_terminal.stop();
	m_receivingCommand = false;
	m_commandBytes.clear();
	if (m_cliTerminal)
		m_cli.send('F', "session_disconnected");
	m_cliTerminal = false;
	m_cliTerminalReady = false;
}

void RDApplication::announceRemoteExecution() const
{
	sendSession(m_allowRemoteExecution ? L"REMOTE-EXECUTION 1" : L"REMOTE-EXECUTION 0");
}

void RDApplication::updateRemoteExecution()
{
	if (!m_remoteExecutionCheck)
		return;
	m_allowRemoteExecution = SendMessageW(m_remoteExecutionCheck, BM_GETCHECK, 0, 0) == BST_CHECKED;
	if (!m_allowRemoteExecution)
	{
		m_receivingCommand = false;
		m_commandBytes.clear();
		if (m_terminal.stop())
			sendRemoteAction('F', "remote_execution_disabled");
	}
	if (m_sessionReady)
		announceRemoteExecution();
	if (!rd::SaveRemoteExecutionAllowed(m_allowRemoteExecution))
		showFeedback(Text(RID_CONFIG_SAVE_FAILED), true);
}

void RDApplication::startRemoteCommand(bool interactive, const std::wstring &command)
{
	if (!m_allowRemoteExecution)
		sendRemoteAction('F', "remote_execution_disabled");
	else if (!m_terminal.start(command, interactive))
		sendRemoteAction('F', "remote_terminal_busy_or_start_failed");
}

void RDApplication::reportDisplay(std::string_view coordinates)
{
	RECT shared{};
	const LONG virtualLeft = GetSystemMetrics(SM_XVIRTUALSCREEN);
	const LONG virtualTop = GetSystemMetrics(SM_YVIRTUALSCREEN);
	const LONG virtualWidth = GetSystemMetrics(SM_CXVIRTUALSCREEN);
	const LONG virtualHeight = GetSystemMetrics(SM_CYVIRTUALSCREEN);
	if (!m_sharer || virtualWidth <= 0 || virtualHeight <= 0)
	{
		sendRemoteAction('F', "remote_display_unavailable");
		return;
	}
	if (!m_sharer->getSharedRect(shared))
		shared = {virtualLeft, virtualTop, virtualLeft + virtualWidth, virtualTop + virtualHeight};
	const LONG width = shared.right - shared.left;
	const LONG height = shared.bottom - shared.top;
	if (coordinates.empty())
	{
		sendRemoteAction('J', "{\"width\":" + std::to_string(width) + ",\"height\":" + std::to_string(height)
			+ ",\"originX\":" + std::to_string(shared.left) + ",\"originY\":" + std::to_string(shared.top) + "}");
		return;
	}
	LONG x = 0;
	LONG y = 0;
	const auto split = coordinates.find(' ');
	if (split == std::string_view::npos)
	{
		sendRemoteAction('F', "invalid_coordinates");
		return;
	}
	const char *middle = coordinates.data() + split;
	const char *end = coordinates.data() + coordinates.size();
	const auto parseX = std::from_chars(coordinates.data(), middle, x);
	const auto parseY = std::from_chars(middle + 1, end, y);
	if (parseX.ec != std::errc{} || parseY.ec != std::errc{} || parseX.ptr != middle || parseY.ptr != end
		|| x < 0 || x >= width || y < 0 || y >= height)
	{
		sendRemoteAction('F', "coordinates_outside_remote_display");
		return;
	}
	x += shared.left - virtualLeft;
	y += shared.top - virtualTop;
	if (x < 0 || x >= virtualWidth || y < 0 || y >= virtualHeight)
	{
		sendRemoteAction('F', "coordinates_outside_remote_display");
		return;
	}
	// Choose the center of the pixel interval in SendInput's normalized virtual desktop.
	INPUT input[3]{};
	for (auto &event : input)
		event.type = INPUT_MOUSE;
	input[0].mi.dx = static_cast<LONG>((static_cast<long long>(x) * 65536 + 32768) / virtualWidth);
	input[0].mi.dy = static_cast<LONG>((static_cast<long long>(y) * 65536 + 32768) / virtualHeight);
	input[0].mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
	input[1].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
	input[2].mi.dwFlags = MOUSEEVENTF_LEFTUP;
	if (SendInput(ARRAYSIZE(input), input, sizeof(INPUT)) != ARRAYSIZE(input))
		sendRemoteAction('F', "remote_input_failed");
	else
		sendRemoteAction('J', "{\"clicked\":true}");
}

void RDApplication::receiveRemoteAction(char action, std::string_view data)
{
	if (!IS_HOST)
	{
		if (m_cliTerminal && (action == 'R' || action == 'X' || action == 'F'
			|| (m_cliTerminalReady && (action == 'O' || action == 'E'))))
		{
			if (action == 'R')
				m_cliTerminalReady = true;
			if (action == 'X' || action == 'F')
				m_cliTerminal = false;
			if (!m_cli.send(action, data))
				sendRemoteAction('C', {});
		}
		else if (m_cliActionPending && (action == 'J' || action == 'F'))
		{
			m_cliActionPending = false;
			m_cli.send(action, data);
		}
		return;
	}
	switch (action)
	{
	case 'D': reportDisplay({}); break;
	case 'M':
		if (!data.empty())
			reportDisplay(data);
		else
			sendRemoteAction('F', "invalid_coordinates");
		break;
	case 'S': startRemoteCommand(true, {}); break;
	case 'B':
		m_commandBytes.clear();
		m_receivingCommand = m_allowRemoteExecution;
		break;
	case 'K':
		if (!m_receivingCommand)
			break;
		if (m_commandBytes.size() <= COMMAND_LIMIT && data.size() <= COMMAND_LIMIT - m_commandBytes.size())
			m_commandBytes.append(data);
		else
			m_commandBytes.assign(COMMAND_LIMIT + 1, '\0');
		break;
	case 'X':
	{
		const bool received = std::exchange(m_receivingCommand, false);
		const auto bytes = std::exchange(m_commandBytes, {});
		const auto command = rd::FromUtf8(bytes);
		if (!m_allowRemoteExecution)
			sendRemoteAction('F', "remote_execution_disabled");
		else if (!received || command.empty() || bytes.size() > COMMAND_LIMIT || bytes.find('\0') != std::string::npos
			|| command.find_first_of(L"\r\n") != std::wstring::npos || rd::ToUtf8(command) != bytes)
			sendRemoteAction('F', "invalid_remote_command");
		else
			startRemoteCommand(false, command);
		break;
	}
	case 'I':
		if (!m_allowRemoteExecution)
			break;
		if (!m_terminal.write(data))
		{
			m_terminal.stop();
			sendRemoteAction('F', "remote_terminal_input_failed");
		}
		break;
	case 'C':
		m_terminal.stop();
		m_receivingCommand = false;
		m_commandBytes.clear();
		break;
	default: break;
	}
}

std::string RDApplication::cliStatus() const
{
	const char *state = m_active ? "connected" : m_cliFailure.empty() ? "connecting" : "failed";
	return "{\"session\":" + rd::JsonString(rd::ToUtf8(m_cliId)) + ",\"state\":"
		+ rd::JsonString(state) + ",\"canControl\":" + (m_sessionReady ? "true" : "false")
		+ ",\"remoteActions\":" + (m_remoteActions ? "true" : "false")
		+ ",\"remoteExecution\":" + (m_remoteActions && m_allowRemoteExecution ? "true" : "false")
		+ ",\"route\":" + (m_active ? rd::JsonString(m_directConnection ? "direct" : "relay") : "null")
		+ ",\"detail\":" + rd::JsonString(m_cliFailure) + "}";
}

void RDApplication::receiveCli(char action, std::string_view data)
{
	if (action == '?')
	{
		m_cli.send('J', cliStatus());
		return;
	}
	if (action == 'Q' && m_headless)
	{
		m_cliQuit = true;
		m_cliExpires = GetTickCount64() + 2500;
		stop();
		m_cli.send('J', "{\"disconnected\":true}");
		return;
	}
	if (action == 'P')
	{
		const auto progress = m_file ? m_file->progress() : rd::RDFileProgress{};
		constexpr const char *states[]{"idle", "preparing", "waiting_for_confirmation", "transferring",
			"verifying", "complete", "interrupted", "rejected", "corrupt"};
		m_cli.send('J', "{\"state\":" + rd::JsonString(states[static_cast<size_t>(progress.m_state)])
			+ ",\"done\":" + std::to_string(progress.m_done) + ",\"total\":" + std::to_string(progress.m_total)
			+ ",\"receivingArmed\":" + (m_cliReceivePath.empty() ? "false" : "true") + "}");
		return;
	}
	if (!m_sessionReady || !m_active)
	{
		m_cli.send('F', "session_has_no_control");
		return;
	}
	switch (action)
	{
	case 'F': case 'H':
		if (!data.empty() && sendFile(rd::FromUtf8(std::string(data)),
			action == 'H' ? rd::RDFileDestination::Desktop : rd::RDFileDestination::ChosenPath))
			m_cli.send('J', "{\"started\":true}");
		else
			m_cli.send('F', "file_send_failed");
		return;
	case 'G':
		if (!m_headless || data.empty() || data.find('\0') != std::string_view::npos || (m_file && m_file->isBusy()))
			m_cli.send('F', "cannot_arm_file_receive");
		else
		{
			m_cliReceivePath = rd::FromUtf8(std::string(data));
			m_cli.send('J', "{\"receivingArmed\":true}");
		}
		return;
	case 'A':
		m_cliReceivePath.clear();
		if (m_file)
			m_file->cancel();
		m_cli.send('J', "{\"paused\":true}");
		return;
	default: break;
	}
	if (!m_remoteActions)
	{
		m_cli.send('F', "remote_host_does_not_support_action");
		return;
	}
	bool sent = false;
	switch (action)
	{
	case 'D': case 'M':
		m_cliActionPending = true;
		sent = sendRemoteAction(action, data);
		break;
	case 'S': case 'X':
		if (!m_allowRemoteExecution)
		{
			m_cli.send('F', "remote_execution_disabled");
			return;
		}
		m_cliTerminal = true;
		m_cliTerminalReady = false;
		sent = action == 'S' ? sendRemoteAction('S', {})
			: data.size() <= COMMAND_LIMIT && sendRemoteAction('B', {}) && sendRemoteChunks('K', data)
				&& sendRemoteAction('X', {});
		break;
	case 'I':
		sent = m_cliTerminal && m_cliTerminalReady && sendRemoteChunks('I', data);
		break;
	case 'C':
		if (m_cliTerminal)
		{
			sendRemoteAction('C', {});
			m_cliTerminal = false;
			m_cli.send('X', "130");
			return;
		}
		break;
	default: break;
	}
	if (!sent)
	{
		if (m_cliTerminal)
			sendRemoteAction('C', {});
		m_cliTerminal = false;
		m_cliActionPending = false;
		m_cli.send('F', "remote_action_send_failed");
	}
}

void RDApplication::pollAutomation()
{
	if (IS_HOST)
	{
		m_terminal.poll([this](char type, std::string_view data) { return sendRemoteAction(type, data); });
		return;
	}
	m_cli.poll([this](char type, std::string_view data) { receiveCli(type, data); }, [this] {
		if (m_cliTerminal)
			sendRemoteAction('C', {});
		m_cliTerminal = false;
		m_cliTerminalReady = false;
		m_cliActionPending = false;
		if (m_cliQuit)
			PostMessageW(m_window, WM_CLOSE, 0, 0);
	});
	if (m_cliExpires && GetTickCount64() >= m_cliExpires)
		DestroyWindow(m_window);
}

bool RDApplication::canShareClipboard() const
{
	return m_sessionReady && m_clipboardEnabled && (IS_HOST || m_remoteClipboard);
}

bool RDApplication::setClipboardSharing(bool enabled)
{
	if (IS_HOST && !rd::SaveClipboardSharing(enabled))
	{
		SendMessageW(m_clipboardCheck, BM_SETCHECK, m_clipboardEnabled ? BST_CHECKED : BST_UNCHECKED, 0);
		showFeedback(Text(RID_CONFIG_SAVE_FAILED), true);
		return false;
	}
	m_clipboardEnabled = enabled;
	m_receivingClipboard = false;
	m_clipboardBuffer.clear();
	m_clipboardSequence = GetClipboardSequenceNumber();
	if (IS_HOST)
	{
		SendMessageW(m_clipboardCheck, BM_SETCHECK, enabled ? BST_CHECKED : BST_UNCHECKED, 0);
		if (m_sessionReady)
			sendSession(enabled ? L"CLIP 1" : L"CLIP 0");
	}
	return true;
}

void RDApplication::updateDirectAllowed()
{
	const bool enabled = SendMessageW(m_directCheck, BM_GETCHECK, 0, 0) == BST_CHECKED;
	if (rd::SaveDirectAllowed(IS_HOST, enabled))
	{
		m_allowDirect = enabled;
		return;
	}
	SendMessageW(m_directCheck, BM_SETCHECK, m_allowDirect ? BST_CHECKED : BST_UNCHECKED, 0);
	showFeedback(Text(RID_CONFIG_SAVE_FAILED), true);
}

void RDApplication::updateClipboard()
{
	const auto sequence = GetClipboardSequenceNumber();
	if (!canShareClipboard() || sequence == m_clipboardSequence || !OpenClipboard(m_window))
		return;
	std::wstring value;
	HANDLE memory = GetClipboardData(CF_UNICODETEXT);
	if (memory)
	{
		const auto *text = static_cast<const wchar_t *>(GlobalLock(memory));
		if (text)
		{
			const size_t capacity = std::min(CLIPBOARD_TEXT_LIMIT + 1, GlobalSize(memory) / sizeof(wchar_t));
			const auto *end = std::find(text, text + capacity, L'\0');
			if (end != text + capacity)
				value.assign(text, end);
			GlobalUnlock(memory);
		}
	}
	CloseClipboard();
	m_clipboardSequence = sequence;
	if (value.empty() || !sendSession(L"C0"))
		return;
	const size_t chunk = rd::SESSION_MESSAGE_LIMIT - 2;
	for (size_t start = 0; start < value.size();)
	{
		size_t count = std::min(chunk, value.size() - start);
		if (start + count < value.size() && IS_HIGH_SURROGATE(value[start + count - 1]))
			--count;
		if (!sendSession(L"C+" + value.substr(start, count)))
			return;
		start += count;
	}
	sendSession(L"C!");
}

void RDApplication::applyClipboard()
{
	if (m_clipboardBuffer.empty() || !OpenClipboard(m_window))
		return;
	const auto size = (m_clipboardBuffer.size() + 1) * sizeof(wchar_t);
	HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, size);
	void *target = memory ? GlobalLock(memory) : nullptr;
	if (target)
	{
		std::memcpy(target, m_clipboardBuffer.c_str(), size);
		GlobalUnlock(memory);
		if (EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, memory))
			memory = nullptr;
	}
	if (memory)
		GlobalFree(memory);
	CloseClipboard();
	m_clipboardSequence = GetClipboardSequenceNumber();
}

void RDApplication::receiveSession(const RDSessionEvent &event)
{
	if (event.m_generation != m_generation || !m_connection)
		return;
	const std::wstring_view data(event.m_data);
	if (IS_HOST && data.empty())
	{
		++m_sessionPeer;
		m_sessionReady = false;
		m_receivingClipboard = false;
		m_clipboardBuffer.clear();
		resetTerminal();
		if (m_file && m_file->isBusy())
			m_file->cancel();
		updateButtons();
		return;
	}
	if ((IS_HOST && data == L"HELLO") || (!IS_HOST && data == L"AVAILABLE"))
	{
		const bool first = !m_sessionReady;
		if (first)
			m_clipboardSequence = GetClipboardSequenceNumber();
		m_sessionReady = true;
		if (IS_HOST)
		{
			sendSession(L"AVAILABLE");
			sendSession(L"DESKTOP-DROP 1");
			sendSession(L"REMOTE-ACTIONS 1");
			announceRemoteExecution();
			sendSession(m_clipboardEnabled ? L"CLIP 1" : L"CLIP 0");
		}
		else if (first)
		{
			sendSession(L"HELLO");
			m_viewer->showSessionTools(true);
		}
		updateButtons();
		return;
	}
	if (!m_sessionReady)
		return;
	if (!IS_HOST && data == L"REMOTE-ACTIONS 1")
	{
		m_remoteActions = true;
		updateButtons();
		return;
	}
	if (!IS_HOST && (data == L"REMOTE-EXECUTION 0" || data == L"REMOTE-EXECUTION 1"))
	{
		m_allowRemoteExecution = data.back() == L'1';
		updateButtons();
		return;
	}
	char action = 0;
	std::string bytes;
	if (rd::DecodeTerminalFrame(data, action, bytes))
	{
		receiveRemoteAction(action, bytes);
		return;
	}
	if (!IS_HOST && data == L"DESKTOP-DROP 1")
	{
		if (!m_peerDesktopDrop && m_registeredFileDrop)
		{
			m_viewerConnectionDetails += L"   |   " + Text(RID_DESKTOP_DROP_HINT);
			m_viewer->setConnectionInfo(Text(m_active ? RID_VIEWER_CONNECTED : RID_VIEWER_CONNECTING)
				+ m_viewerConnectionDetails);
		}
		m_peerDesktopDrop = true;
		return;
	}
	if (!IS_HOST && (data == L"CLIP 1" || data == L"CLIP 0"))
	{
		m_remoteClipboard = data == L"CLIP 1";
		m_receivingClipboard = false;
		m_clipboardBuffer.clear();
		return;
	}
	if (data.substr(0, 3) == L"FA " || data.substr(0, 3) == L"FR ")
	{
		if (m_file)
			m_file->resolveOffer(data.substr(3), data[1] == L'A');
		return;
	}
	rd::RDFileOffer offer;
	if (rd::DecodeFileOffer(data, offer))
	{
		acceptFile(offer);
		return;
	}
	if (!canShareClipboard())
		return;
	if (data == L"C0")
	{
		m_receivingClipboard = true;
		m_clipboardBuffer.clear();
	}
	else if (data == L"C!" && m_receivingClipboard)
	{
		m_receivingClipboard = false;
		applyClipboard();
		m_clipboardBuffer.clear();
	}
	else if (m_receivingClipboard && data.substr(0, 2) == L"C+")
	{
		if (data.size() - 2 <= CLIPBOARD_TEXT_LIMIT - m_clipboardBuffer.size()
			&& data.find(L'\0', 2) == std::wstring_view::npos)
			m_clipboardBuffer.append(data.substr(2));
		else
		{
			m_receivingClipboard = false;
			m_clipboardBuffer.clear();
		}
	}
}

void RDApplication::acceptFile(const rd::RDFileOffer &offer)
{
	const bool desktop = offer.m_destination == rd::RDFileDestination::Desktop;
	if ((desktop && !IS_HOST) || m_promptingForFile || (m_file && m_file->isBusy()))
	{
		sendSession(L"FR " + offer.m_token);
		return;
	}
	if (m_headless)
	{
		receiveFile(offer, std::exchange(m_cliReceivePath, {}));
		return;
	}
	const auto generation = m_generation;
	const auto peer = m_sessionPeer;
	m_promptingForFile = true;
	const auto title = Text(RID_FILE_RECEIVE);
	const auto question = Text(desktop ? RID_DESKTOP_FILE_OFFER : RID_FILE_OFFER) + L"\n\n" + offer.m_name + L"\n"
		+ std::to_wstring(offer.m_size) + L" bytes";
	const auto choice = MessageBoxW(sessionDialogOwner(), question.c_str(), title.c_str(), MB_OKCANCEL | MB_ICONINFORMATION);
	std::wstring path;
	if (choice == IDOK && generation == m_generation && peer == m_sessionPeer)
	{
		path = desktop ? DesktopFilePath(offer.m_name) : SelectFile(sessionDialogOwner(), offer.m_name);
		if (desktop && path.empty())
			showFeedback(Text(RID_DESKTOP_FILE_UNAVAILABLE), true);
	}
	m_promptingForFile = false;
	if (generation != m_generation || peer != m_sessionPeer || !m_sessionReady)
		return;
	receiveFile(offer, path);
}

void RDApplication::receiveFile(const rd::RDFileOffer &offer, const std::wstring &destination)
{
	auto path = destination;
	if (!path.empty() && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES)
	{
		showFeedback(Text(RID_FILE_EXISTS), true);
		path.clear();
	}
	if (path.empty())
	{
		sendSession(L"FR " + offer.m_token);
		return;
	}
	if (!m_file)
		m_file = std::make_unique<rd::RDFileTransfer>();
	if (m_file->receive(m_settings, m_sessionCode, path, offer))
	{
		if (!sendSession(L"FA " + offer.m_token))
			m_file->cancel();
		if (m_viewer)
			m_viewer->setFileTransferActive(true);
		SetTimer(m_window, FILE_PROGRESS_TIMER, 200, nullptr);
	}
	else
	{
		sendSession(L"FR " + offer.m_token);
	}
}

HWND RDApplication::sessionDialogOwner() const
{
	return m_viewer ? m_viewer->window() : m_window;
}

void RDApplication::showSessionTools()
{
	if (!m_sessionReady || m_promptingForFile)
		return;
	const auto generation = m_generation;
	const auto peer = m_sessionPeer;
	const bool busy = m_file && m_file->isBusy();
	const bool clipboardAvailable = IS_HOST || m_remoteClipboard;
	const auto title = Text(RID_SESSION_TOOLS);
	const auto heading = Text(RID_FILE_ACTIONS);
	const auto fileLabel = Text(busy ? RID_FILE_PAUSE : RID_FILE_SEND);
	const auto clipboardLabel = Text(m_clipboardEnabled ? RID_CLIPBOARD_DISABLE : RID_CLIPBOARD_ENABLE);
	const TASKDIALOG_BUTTON buttons[]{{100, fileLabel.c_str()}, {101, clipboardLabel.c_str()}};
	TASKDIALOGCONFIG dialog{};
	dialog.cbSize = sizeof(dialog);
	dialog.hwndParent = sessionDialogOwner();
	dialog.dwCommonButtons = TDCBF_CANCEL_BUTTON;
	dialog.pszWindowTitle = title.c_str();
	dialog.pszMainInstruction = heading.c_str();
	dialog.cButtons = clipboardAvailable ? 2 : 1;
	dialog.pButtons = buttons;
	int choice = 0;
	if (FAILED(TaskDialogIndirect(&dialog, &choice, nullptr, nullptr)) || generation != m_generation
		|| peer != m_sessionPeer || !m_sessionReady)
		return;
	if (choice == 101)
	{
		if (setClipboardSharing(!m_clipboardEnabled))
			showFeedback(Text(canShareClipboard() ? RID_CLIPBOARD_ON : RID_CLIPBOARD_OFF));
	}
	else if (choice == 100 && busy)
	{
		if (m_file)
			m_file->cancel();
	}
	else if (choice == 100)
		startFileTransfer();
}

void RDApplication::handleFullscreenFile(HWND viewer)
{
	if (!m_sessionReady || m_promptingForFile || !m_viewer || m_viewer->window() != viewer)
		return;
	if (m_file && m_file->isBusy())
		m_file->cancel();
	else
		startFileTransfer();
}

void RDApplication::startFileTransfer()
{
	if (!m_sessionReady || m_promptingForFile || (m_file && m_file->isBusy()))
		return;
	const auto generation = m_generation;
	const auto peer = m_sessionPeer;
	m_promptingForFile = true;
	const auto path = SelectFile(sessionDialogOwner());
	m_promptingForFile = false;
	if (path.empty() || generation != m_generation || peer != m_sessionPeer || !m_sessionReady)
		return;
	sendFile(path, rd::RDFileDestination::ChosenPath);
}

bool RDApplication::canDropFile() const
{
	return m_viewer && m_sessionReady && m_peerDesktopDrop && !m_promptingForFile && (!m_file || !m_file->isBusy());
}

bool RDApplication::sendFile(const std::wstring &path, rd::RDFileDestination destination)
{
	if (!m_file)
		m_file = std::make_unique<rd::RDFileTransfer>();
	if (!m_file->send(m_settings, m_sessionCode, path, destination))
		return false;
	if (m_viewer)
		m_viewer->setFileTransferActive(true);
	SetTimer(m_window, FILE_PROGRESS_TIMER, 200, nullptr);
	return true;
}

void RDApplication::updateFileProgress()
{
	if (!m_file)
		return;
	rd::RDFileOffer offer;
	if (m_file->takeOffer(offer) && !sendSession(rd::EncodeFileOffer(offer)))
		m_file->cancel();
	const auto progress = m_file->progress();
	UINT label = RID_FILE_INTERRUPTED;
	switch (progress.m_state)
	{
	case rd::RDFileState::Preparing: label = RID_FILE_PREPARE; break;
	case rd::RDFileState::Offered: label = RID_FILE_WAIT; break;
	case rd::RDFileState::Transferring: label = RID_FILE_PROGRESS; break;
	case rd::RDFileState::Verifying: label = RID_FILE_VERIFY; break;
	case rd::RDFileState::Complete: label = RID_FILE_DONE; break;
	case rd::RDFileState::Rejected: label = RID_FILE_REJECTED; break;
	case rd::RDFileState::Corrupt: label = RID_FILE_CORRUPT; break;
	default: break;
	}
	auto status = Text(label);
	if (label == RID_FILE_PROGRESS)
	{
		wchar_t formatted[48]{};
		const auto percent = progress.m_total
			? static_cast<unsigned int>(100.0 * static_cast<double>(progress.m_done) / static_cast<double>(progress.m_total))
			: 0;
		swprintf_s(formatted, status.c_str(), percent);
		status = formatted;
	}
	if (status != m_feedback)
	{
		showFeedback(status, label == RID_FILE_INTERRUPTED || label == RID_FILE_CORRUPT);
		if (m_viewer)
			m_viewer->setConnectionInfo(status + m_viewerConnectionDetails);
	}
	if (!m_file->isBusy())
	{
		if (m_viewer)
			m_viewer->setFileTransferActive(false);
		KillTimer(m_window, FILE_PROGRESS_TIMER);
	}
}

void RDApplication::updateButtons()
{
	const UINT label = !m_connection ? (IS_HOST ? RID_SHARE : RID_CONNECT)
		: !m_active ? RID_CANCEL : IS_HOST ? RID_STOP_SHARE : RID_DISCONNECT;
	SetLabel(m_primary, label);
	EnableWindow(m_settingsButton, !m_connection);
	SendMessageW(m_code, EM_SETREADONLY, IS_HOST || m_connection != nullptr, 0);
	ShowWindow(m_code, !m_settingsOpen && (!IS_HOST || m_active) ? SW_SHOW : SW_HIDE);
	if (m_copy)
		ShowWindow(m_copy, m_active && !m_settingsOpen ? SW_SHOW : SW_HIDE);
	for (HWND permission : m_permissions)
		ShowWindow(permission, m_settingsOpen ? SW_HIDE : SW_SHOW);
	EnableWindow(m_directCheck, !m_connection);
	if (m_sessionTools)
		ShowWindow(m_sessionTools, m_sessionReady && m_active && !m_settingsOpen ? SW_SHOW : SW_HIDE);
	if (m_terminalButton)
	{
		SetLabel(m_terminalButton, m_allowRemoteExecution ? RID_REMOTE_TERMINAL : RID_REMOTE_TERMINAL_DISABLED);
		EnableWindow(m_terminalButton, m_allowRemoteExecution);
		ShowWindow(m_terminalButton, m_remoteActions && m_active && !m_settingsOpen ? SW_SHOW : SW_HIDE);
	}
}

void RDApplication::command(WPARAM wParam)
{
	const auto id = static_cast<RDControlId>(LOWORD(wParam));
	const WORD notification = HIWORD(wParam);
	if (id == RelayPresetId && notification == CBN_SELCHANGE)
	{
		selectRelay();
		return;
	}
	if (id == PairCodeId || id == RelayAddressId || id == ApiKeyId || id == FingerprintId)
	{
		if (notification == EN_CHANGE)
		{
			m_feedback.clear();
			if (id != PairCodeId && m_settingsOpen && !m_loadingRelay)
			{
				auto &row = m_relays[m_relayIndex];
				++row.m_revision;
				row.m_result = {};
				InvalidateRect(m_relayPreset, nullptr, TRUE);
			}
		}
		redraw();
		return;
	}
	if (notification != BN_CLICKED)
		return;
	switch (id)
	{
	case ConnectButtonId: primaryAction(); break;
	case SettingsButtonId: if (!m_connection) openScreen(true); break;
	case SaveButtonId: saveSettings(); break;
	case TestRelayButtonId: startRelayCheck(m_relayIndex); break;
	case AdvancedButtonId:
		m_advancedOpen = !m_advancedOpen;
		m_feedback.clear();
		layoutScreen();
		SetFocus(m_advancedOpen ? m_fingerprint : m_advanced);
		break;
	case BackButtonId: openScreen(false); break;
	case CopyButtonId: copyCode(); break;
	case SessionToolsButtonId: showSessionTools(); break;
	case TerminalButtonId: openTerminal(); break;
	case AllowRemoteExecutionId: updateRemoteExecution(); break;
	case ShareClipboardId:
		if (m_clipboardCheck)
			setClipboardSharing(SendMessageW(m_clipboardCheck, BM_GETCHECK, 0, 0) == BST_CHECKED);
		break;
	case AllowDirectId: updateDirectAllowed(); break;
	default: break;
	}
}

void RDApplication::drawField(Gdiplus::Graphics &graphics, int y, int width, bool focused) const
{
	const Gdiplus::RectF rectangle(FORM_X, static_cast<float>(y), static_cast<float>(width), FIELD_HEIGHT);
	ui::box(graphics, rectangle, 4, ui::white, focused ? ui::action : ui::line, focused ? 1.5f : 1.0f);
}

void RDApplication::drawFooter(Gdiplus::Graphics &graphics) const
{
	Gdiplus::SolidBrush background(ui::footer);
	const int footerY = screenHeight() - FOOTER_HEIGHT;
	graphics.FillRectangle(&background, 0, footerY, WINDOW_WIDTH, FOOTER_HEIGHT);
	ui::stroke(graphics, 0, static_cast<float>(footerY), WINDOW_WIDTH,
		static_cast<float>(footerY), ui::separator);
	if (!m_settingsOpen)
	{
		const bool configured = !m_settings.m_address.empty();
		auto status = Text(RID_UNCONFIGURED);
		if (configured)
		{
			const auto &result = m_homeRelay.m_result;
			const auto latency = result.m_label == RID_RELAY_REACHABLE ? std::to_wstring(result.m_latency) + L" ms"
				: Text(result.m_label);
			status = Text(RID_CONFIGURED) + latency + L" · " + Text(RELAY_LABELS[RelayIndex(m_settings.m_address)]);
		}
		ui::dot(graphics, FORM_X + 3, static_cast<float>(footerY + 28), 3,
			configured ? ui::action : Gdiplus::Color(119, 129, 145));
		ui::text(graphics, status.c_str(), {FORM_X + 13, static_cast<float>(footerY + 14),
			ACTION_X - FORM_X - 25, 28}, 13, ui::muted);
	}
}

void RDApplication::drawForm(Gdiplus::Graphics &graphics) const
{
	const HWND focus = GetFocus();
	if (m_settingsOpen)
	{
		ui::text(graphics, Text(RID_SETTINGS).c_str(), {FORM_X, 16, FORM_WIDTH, 36}, 25, ui::ink, true);
		ui::text(graphics, Text(RID_RELAY_PRESET).c_str(), {FORM_X, PRESET_Y - 24, FORM_WIDTH, 22}, 14, ui::ink);
		ui::text(graphics, Text(RID_RELAY_ADDRESS).c_str(), {FORM_X, ADDRESS_Y - 27, FORM_WIDTH, 22}, 14, ui::ink);
		drawField(graphics, ADDRESS_Y, FORM_WIDTH, focus == m_address);
		const bool locked = rd::IS_PUBLIC_BETA && m_relayIndex != CUSTOM_RELAY;
		ui::text(graphics, Text(locked ? RID_KEY_BUILT_IN : RID_KEY).c_str(),
			{FORM_X, KEY_Y - 27, FORM_WIDTH, 22}, 14, ui::ink);
		drawField(graphics, KEY_Y, FORM_WIDTH, focus == m_key);
		if (m_advancedOpen)
		{
			ui::text(graphics, Text(RID_TLS_FINGERPRINT).c_str(), {FORM_X, FINGERPRINT_Y - 27, FORM_WIDTH, 22}, 14, ui::ink);
			drawField(graphics, FINGERPRINT_Y, FORM_WIDTH, focus == m_fingerprint);
			if (!IS_HOST)
				ui::text(graphics, Text(RID_TRANSPORT).c_str(), {FORM_X, TRANSPORT_Y - 27, FORM_WIDTH, 22}, 14, ui::ink);
		}
	}
	else
	{
		ui::text(graphics, Text(IS_HOST ? RID_SHARE_HEADING : RID_CONNECT_HEADING).c_str(),
			{FORM_X, 20, FORM_WIDTH, 40}, 29, ui::ink, true);
		ui::text(graphics, Text(IS_HOST ? RID_SHARE_HINT : RID_CONNECT_HINT).c_str(),
			{FORM_X, 62, FORM_WIDTH, 22}, 14, ui::muted);
		ui::text(graphics, Text(RID_CODE).c_str(), {FORM_X, 86, FORM_WIDTH, 22}, 14, ui::ink);
		ui::box(graphics, {FORM_X, PAIR_CODE_Y, PAIR_CODE_WIDTH, PAIR_CODE_HEIGHT}, 6,
			IS_HOST && !m_active ? ui::paper : ui::white,
			focus == m_code ? ui::action : ui::line, focus == m_code ? 1.5f : 1.0f);
		if (IS_HOST)
		{
			if (!m_active)
				ui::text(graphics, Text(RID_CODE_PENDING).c_str(), {FORM_X + 12, PAIR_CODE_Y,
					PAIR_CODE_WIDTH - 24, PAIR_CODE_HEIGHT}, 15, ui::muted);
			ui::stroke(graphics, FORM_X, 222, WINDOW_WIDTH - FORM_X, 222, ui::separator);
			ui::text(graphics, Text(RID_HOST_PERMISSIONS).c_str(), {FORM_X, 229, FORM_WIDTH, 22}, 14, ui::ink, true);
		}
	}
	if (!m_feedback.empty())
	{
		const auto foreground = m_feedbackError ? ui::danger : ui::muted;
		const float y = m_settingsOpen ? static_cast<float>(screenHeight() - 94)
			: SHARE_ACTION_Y + 2.0f;
		const int width = m_settingsOpen ? FORM_WIDTH : IS_HOST ? ACTION_X - FORM_X - 12
			: m_remoteActions ? PAIR_CODE_WIDTH : FORM_WIDTH;
		ui::text(graphics, m_feedback.c_str(), {FORM_X, y, static_cast<float>(width), 27}, 13, foreground);
	}
}

void RDApplication::drawRelayRow(const DRAWITEMSTRUCT &item) const
{
	const bool edit = (item.itemState & ODS_COMBOBOXEDIT) != 0;
	const bool selected = !edit && (item.itemState & ODS_SELECTED) != 0;
	const bool focused = (item.itemState & ODS_FOCUS) != 0;
	const int saved = SaveDC(item.hDC);
	FillRect(item.hDC, &item.rcItem, GetSysColorBrush(selected ? COLOR_HIGHLIGHT : COLOR_WINDOW));
	if (item.itemID < m_relays.size())
	{
		const auto result = m_relays[item.itemID].m_result;
		const auto foreground = GetSysColor(selected ? COLOR_HIGHLIGHTTEXT : COLOR_WINDOWTEXT);
		const bool ok = result.m_label == RID_RELAY_REACHABLE;
		const bool waiting = result.m_label == RID_RELAY_UNTESTED || result.m_label == RID_RELAY_TESTING
			|| result.m_label == RID_RELAY_KEY_REQUIRED;
		const auto lamp = ok ? Gdiplus::Color(20, 127, 72)
			: waiting ? Gdiplus::Color(39, 105, 201) : ui::danger;
		{
			Gdiplus::Graphics graphics(item.hDC);
			graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
			ui::dot(graphics, static_cast<float>(item.rcItem.left + pixels(12)),
				static_cast<float>((item.rcItem.top + item.rcItem.bottom) / 2), static_cast<float>(pixels(4)), lamp);
		}
		SelectObject(item.hDC, m_editFont);
		SetBkMode(item.hDC, TRANSPARENT);
		SetTextColor(item.hDC, foreground);
		RECT labelRect = item.rcItem;
		labelRect.left += pixels(24);
		labelRect.right -= pixels(138);
		const auto label = Text(RELAY_LABELS[item.itemID]);
		const UINT flags = DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS;
		DrawTextW(item.hDC, label.c_str(), -1, &labelRect, flags);
		RECT statusRect = item.rcItem;
		statusRect.left = labelRect.right + pixels(8);
		statusRect.right -= pixels(12);
		wchar_t latency[48]{};
		const auto status = Text(result.m_label);
		if (ok)
			swprintf_s(latency, status.c_str(), result.m_latency);
		DrawTextW(item.hDC, ok ? latency : status.c_str(), -1, &statusRect, flags | DT_RIGHT);
	}
	if (focused)
		DrawFocusRect(item.hDC, &item.rcItem);
	RestoreDC(item.hDC, saved);
}

void RDApplication::drawButton(const DRAWITEMSTRUCT &item) const
{
	const auto id = static_cast<RDControlId>(item.CtlID);
	DWORD_PTR hot = 0;
	GetWindowSubclass(item.hwndItem, ButtonHover, BUTTON_SUBCLASS_ID, &hot);
	const bool over = hot != 0;
	const bool pressed = (item.itemState & ODS_SELECTED) != 0;
	const bool disabled = (item.itemState & ODS_DISABLED) != 0;
	const bool focused = (item.itemState & ODS_FOCUS) != 0 && (item.itemState & ODS_NOFOCUSRECT) == 0;
	const float width = static_cast<float>(item.rcItem.right) / m_scale;
	const float height = static_cast<float>(item.rcItem.bottom) / m_scale;
	const bool primary = (id == ConnectButtonId && !m_connection) || id == SaveButtonId;
	const Gdiplus::Color primaryFill = pressed ? Gdiplus::Color(27, 57, 119)
		: over ? Gdiplus::Color(34, 68, 138) : ui::action;
	const Gdiplus::Color neutralFill = pressed ? Gdiplus::Color(228, 234, 243)
		: over ? Gdiplus::Color(247, 249, 252) : ui::white;
	{
		Gdiplus::Graphics graphics(item.hDC);
		graphics.Clear(id == ConnectButtonId || id == CopyButtonId || id == TestRelayButtonId
			|| id == SessionToolsButtonId || id == TerminalButtonId ? ui::paper : ui::footer);
		ConfigureDrawing(graphics, m_scale);
		const Gdiplus::RectF bounds(0.5f, 0.5f, width - 1, height - 1);
		const Gdiplus::Color border = primary ? Gdiplus::Color(0, 0, 0, 0) : ui::line;
		ui::box(graphics, bounds, 4, primary ? primaryFill : neutralFill, border);
		if (focused)
		{
			Gdiplus::GraphicsPath outline;
			ui::roundedPath(outline, {3, 3, width - 6, height - 6}, 3);
			Gdiplus::Pen pen(primary ? ui::white : ui::action, 1);
			pen.SetDashStyle(Gdiplus::DashStyleDot);
			graphics.DrawPath(&pen, &outline);
		}
	}
	const auto label = ReadEdit(item.hwndItem);
	const auto foreground = disabled ? ui::muted : primary ? ui::white : ui::ink;
	RECT rectangle = item.rcItem;
	const int saved = SaveDC(item.hDC);
	SelectObject(item.hDC, m_editFont);
	SetBkMode(item.hDC, TRANSPARENT);
	SetTextColor(item.hDC, RGB(foreground.GetR(), foreground.GetG(), foreground.GetB()));
	DrawTextW(item.hDC, label.c_str(), -1, &rectangle, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
	RestoreDC(item.hDC, saved);
}

void RDApplication::paint() const
{
	PAINTSTRUCT paint{};
	HDC target = BeginPaint(m_window, &paint);
	RECT rectangle{};
	GetClientRect(m_window, &rectangle);
	PaintBuffered(target, rectangle, [this](HDC device) {
		Gdiplus::Graphics graphics(device);
		graphics.Clear(ui::paper);
		ConfigureDrawing(graphics, m_scale);
		drawFooter(graphics);
		drawForm(graphics);
	});
	EndPaint(m_window, &paint);
}

LRESULT CALLBACK RDApplication::WindowProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
	if (message == WM_NCCREATE)
	{
		const auto *creation = reinterpret_cast<const CREATESTRUCTW *>(lParam);
		auto *application = static_cast<RDApplication *>(creation->lpCreateParams);
		application->m_window = window;
		SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(application));
	}
	auto *application = reinterpret_cast<RDApplication *>(GetWindowLongPtrW(window, GWLP_USERDATA));
	if (!application)
		return DefWindowProcW(window, message, wParam, lParam);
	switch (message)
	{
	case WM_CREATE: return application->createControls() ? 0 : -1;
	case WM_PAINT: application->paint(); return 0;
	case WM_ERASEBKGND: return 1;
	case WM_MEASUREITEM:
		if (wParam == RelayPresetId)
		{
			reinterpret_cast<MEASUREITEMSTRUCT *>(lParam)->itemHeight = application->pixels(PRESET_HEIGHT);
			return TRUE;
		}
		return DefWindowProcW(window, message, wParam, lParam);
	case WM_DRAWITEM:
	{
		const auto &item = *reinterpret_cast<const DRAWITEMSTRUCT *>(lParam);
		if (wParam == RelayPresetId)
			application->drawRelayRow(item);
		else
			PaintBuffered(item.hDC, item.rcItem, [&](HDC device) {
				auto bufferedItem = item;
				bufferedItem.hDC = device;
				application->drawButton(bufferedItem);
			});
		return TRUE;
	}
	case WM_TIMER:
		if (wParam == RELAY_CHECK_TIMER)
			application->pollRelayChecks();
		else if (wParam == FILE_PROGRESS_TIMER)
			application->updateFileProgress();
		else if (wParam == AUTOMATION_TIMER)
			application->pollAutomation();
		else if (wParam == COPY_FEEDBACK_TIMER)
		{
			KillTimer(window, COPY_FEEDBACK_TIMER);
			SetLabel(application->m_copy, RID_COPY);
		}
		return 0;
	case WM_CLIPBOARDUPDATE: application->updateClipboard(); return 0;
	case rd::SESSION_TOOLS: application->showSessionTools(); return 0;
	case rd::SESSION_FILE_ACTION: application->handleFullscreenFile(reinterpret_cast<HWND>(lParam)); return 0;
	case SESSION_DATA_EVENT:
	{
		const std::unique_ptr<RDSessionEvent> event(reinterpret_cast<RDSessionEvent *>(lParam));
		application->receiveSession(*event);
		return 0;
	}
	case WM_COMMAND: application->command(wParam); return 0;
	case rd::TRANSPORT_EVENT: application->receiveTransport(lParam); return 0;
	case rd::SCREEN_EVENT: application->receiveScreen(wParam, lParam); return 0;
	case WM_CTLCOLOREDIT:
	case WM_CTLCOLORSTATIC:
	{
		const HDC dc = reinterpret_cast<HDC>(wParam);
		SetTextColor(dc, RGB(ui::ink.GetR(), ui::ink.GetG(), ui::ink.GetB()));
		const auto control = reinterpret_cast<HWND>(lParam);
		const auto &permissions = application->m_permissions;
		if (std::find(permissions.begin(), permissions.end(), control) != permissions.end())
		{
			const COLORREF paper = RGB(ui::paper.GetR(), ui::paper.GetG(), ui::paper.GetB());
			SetBkColor(dc, paper);
			SetDCBrushColor(dc, paper);
			return reinterpret_cast<LRESULT>(GetStockObject(DC_BRUSH));
		}
		SetBkColor(dc, RGB(255, 255, 255));
		return reinterpret_cast<LRESULT>(GetStockObject(WHITE_BRUSH));
	}
	case WM_DESTROY:
	{
		KillTimer(window, RELAY_CHECK_TIMER);
		if (application->m_listeningClipboard)
			RemoveClipboardFormatListener(window);
		application->stop();
		MSG queued{};
		while (PeekMessageW(&queued, window, rd::TRANSPORT_EVENT, rd::TRANSPORT_EVENT, PM_REMOVE))
			application->receiveTransport(queued.lParam);
		while (PeekMessageW(&queued, window, SESSION_DATA_EVENT, SESSION_DATA_EVENT, PM_REMOVE))
			delete reinterpret_cast<RDSessionEvent *>(queued.lParam);
		if (application->m_editFont)
			DeleteObject(application->m_editFont);
		if (application->m_codeFont)
			DeleteObject(application->m_codeFont);
		PostQuitMessage(0);
		return 0;
	}
	default: return DefWindowProcW(window, message, wParam, lParam);
	}
}

int RDApplication::run(HINSTANCE instance, int showCommand, const std::wstring &session, const std::wstring &code)
{
	m_instance = instance;
	if (IS_HOST)
	{
		m_allowRemoteExecution = rd::LoadRemoteExecutionAllowed();
		m_clipboardEnabled = rd::LoadClipboardSharing();
	}
	m_allowDirect = rd::LoadDirectAllowed(IS_HOST);
	m_headless = !session.empty();
	if (m_headless)
	{
		m_cliId = session;
		if (!m_cli.open(session))
			return 1;
		m_cliExpires = GetTickCount64() + 45000;
	}
	m_settings = rd::LoadPreferences(IS_HOST);
	INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES};
	InitCommonControlsEx(&controls);
	SetProcessDPIAware();

	RECT work{};
	SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
	HDC device = GetDC(nullptr);
	const float dpi = static_cast<float>(GetDeviceCaps(device, LOGPIXELSX));
	ReleaseDC(nullptr, device);
	constexpr DWORD style = WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
	constexpr DWORD extendedStyle = WS_EX_APPWINDOW;
	RECT frame{};
	AdjustWindowRectEx(&frame, style, FALSE, extendedStyle);
	const int frameWidth = frame.right - frame.left;
	const int frameHeight = frame.bottom - frame.top;
	m_scale = std::max(0.5f, std::min({dpi / 96.0f,
		static_cast<float>(work.right - work.left - frameWidth - 20) / WINDOW_WIDTH,
		static_cast<float>(work.bottom - work.top - frameHeight - 20) / SETTINGS_HEIGHT}));

	WNDCLASSEXW windowClass{};
	windowClass.cbSize = sizeof(windowClass);
	windowClass.lpfnWndProc = WindowProcedure;
	windowClass.hInstance = instance;
	windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
	windowClass.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
	windowClass.lpszClassName = APP_CLASS;
	if (!RegisterClassExW(&windowClass))
		return 1;
	const int width = pixels(WINDOW_WIDTH) + frameWidth;
	const int height = pixels(HOME_HEIGHT) + frameHeight;
	HWND window = CreateWindowExW(extendedStyle, APP_CLASS,
		Text(IS_HOST ? RID_HOST_TITLE : RID_CONTROLLER_TITLE).c_str(), style,
		work.left + (work.right - work.left - width) / 2, work.top + (work.bottom - work.top - height) / 2,
		width, height, nullptr, nullptr, instance, this);
	if (!window)
		return 1;
	const COLORREF caption = RGB(ui::footer.GetR(), ui::footer.GetG(), ui::footer.GetB());
	DwmSetWindowAttribute(window, DWMWA_CAPTION_COLOR, &caption, sizeof(caption));
	SetTimer(window, AUTOMATION_TIMER, 25, nullptr);
	if (m_headless)
	{
		SetWindowTextW(m_code, code.c_str());
		primaryAction();
	}
	else
	{
		ShowWindow(window, showCommand);
		UpdateWindow(window);
		SetFocus(IS_HOST ? m_primary : m_code);
	}

	MSG message{};
	BOOL result = 0;
	while ((result = GetMessageW(&message, nullptr, 0, 0)) > 0)
	{
		if (m_viewer && m_viewer->handleShortcut(message))
			continue;
		if (message.message == WM_KEYDOWN && (message.hwnd == window || IsChild(window, message.hwnd)))
		{
			const HWND focus = GetFocus();
			if (message.wParam == VK_ESCAPE && m_settingsOpen)
			{
				openScreen(false);
				continue;
			}
			if (message.wParam == VK_RETURN
				&& (focus == m_code || focus == m_address || focus == m_key || focus == m_fingerprint))
			{
				if (focus == m_code)
					primaryAction();
				else
					saveSettings();
				continue;
			}
		}
		if (!IsDialogMessageW(window, &message))
		{
			TranslateMessage(&message);
			DispatchMessageW(&message);
		}
	}
	return result < 0 ? 1 : static_cast<int>(message.wParam);
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR arguments, int showCommand)
{
	if (lstrcmpW(arguments, L"--save-relay-preset") == 0)
	{
		if (rd::IS_PUBLIC_BETA)
			return 2;
		rd::RDConnectionSettings settings;
		settings.m_address = rd::ReadEnvironment(L"REMOTE_DESK_RELAY");
		settings.m_apiKey = rd::ReadEnvironment(L"REMOTE_DESK_API_KEY");
		settings.m_fingerprint = NormalizeFingerprint(rd::ReadEnvironment(L"REMOTE_DESK_TLS_SHA256"));
		const auto index = RelayIndex(settings.m_address);
		if (index == CUSTOM_RELAY || settings.m_apiKey.empty() || settings.m_apiKey.size() > 512
			|| settings.m_apiKey.find_first_of(L" \t\r\n") != std::wstring::npos
			|| (!settings.m_fingerprint.empty() && !IsValidFingerprint(settings.m_fingerprint)))
			return 2;
		return rd::SaveRelayPreset(rd::RELAY_PRESETS[index], settings) ? 0 : 1;
	}
	WSADATA network{};
	if (WSAStartup(MAKEWORD(2, 2), &network) != 0)
		return 1;
	std::wstring session;
	std::wstring code;
	if (!IS_HOST && *arguments)
	{
		int count = 0;
		auto *values = CommandLineToArgvW(GetCommandLineW(), &count);
		if (!values)
		{
			WSACleanup();
			return 1;
		}
		const std::vector<std::wstring> args(values + 1, values + count);
		LocalFree(values);
		if (args.size() == 3 && args[0] == L"--worker" && rd::IsSessionId(args[1]) && rd::IsPairingCode(args[2]))
		{
			session = args[1];
			code = args[2];
		}
		else
		{
			int cliResult = 1;
			if (args.size() == 2 && args[0] == L"--console" && rd::IsSessionId(args[1]))
			{
				if (AllocConsole())
				{
					SetConsoleTitleW(Text(RID_REMOTE_TERMINAL).c_str());
					cliResult = rd::RunCli({L"shell", args[1]});
					if (cliResult != 0)
						Sleep(2500);
				}
			}
			else
			{
				rd::AttachCliConsole();
				if (args.size() == 2 && args[0] == L"config" && args[1] == L"test")
				{
					const auto result = CheckRelay(rd::LoadPreferences(false));
					cliResult = result.m_label == RID_RELAY_REACHABLE ? 0 : 1;
					rd::WriteCli(cliResult != 0, "{\"reachable\":" + std::string(cliResult == 0 ? "true" : "false")
						+ ",\"latencyMs\":" + std::to_string(result.m_latency)
						+ (cliResult == 0 ? "" : ",\"detail\":" + rd::JsonString(rd::ToUtf8(Text(result.m_label)))) + "}\n");
				}
				else
				{
					cliResult = rd::RunCli(args);
				}
			}
			WSACleanup();
			return cliResult;
		}
	}
	const HRESULT ole = OleInitialize(nullptr);
	Gdiplus::GdiplusStartupInput graphicsInput;
	ULONG_PTR token = 0;
	int result = 1;
	if (SUCCEEDED(ole) && Gdiplus::GdiplusStartup(&token, &graphicsInput, nullptr) == Gdiplus::Ok)
	{
		{
			// ATL's ActiveX container locks the module until its host window is released.
			RDActiveXModule activeXModule;
			RDApplication application;
			result = application.run(instance, showCommand, session, code);
		}
		Gdiplus::GdiplusShutdown(token);
	}
	if (SUCCEEDED(ole))
		OleUninitialize();
	WSACleanup();
	return result;
}
