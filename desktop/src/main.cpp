// File: main.cpp
// Author: Codex, 2026-11-18
// Purpose: Native controller and host windows for Remote Desk.
// Copyright: Remote Desk project contributors.

#include <winsock2.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <ole2.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>

#include "connection.h"
#include "drawing.h"
#include "preferences.h"
#include "resources.h"
#include "screen.h"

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
constexpr int WINDOW_HEIGHT = 292;
constexpr int BASIC_SETTINGS_HEIGHT = 304;
constexpr int SETTINGS_HEIGHT = IS_HOST ? 368 : 428;
constexpr int FORM_X = 28;
constexpr int FORM_WIDTH = WINDOW_WIDTH - 2 * FORM_X;
constexpr int FIELD_HEIGHT = 38;
constexpr int ACTION_WIDTH = 104;
constexpr int ACTION_X = WINDOW_WIDTH - FORM_X - ACTION_WIDTH;
constexpr int CODE_WIDTH = FORM_WIDTH - ACTION_WIDTH - 12;
constexpr int CODE_Y = 126;
constexpr int ADDRESS_Y = 85;
constexpr int KEY_Y = 155;
constexpr int FINGERPRINT_Y = 225;
constexpr int TRANSPORT_Y = 293;
constexpr int FOOTER_Y = 236;
constexpr int FOOTER_BUTTON_Y = 247;
constexpr int FOOTER_BUTTON_HEIGHT = 34;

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
	AdvancedButtonId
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

std::wstring Trim(std::wstring value)
{
	const auto start = value.find_first_not_of(L" \t\r\n");
	if (start == std::wstring::npos)
		return {};
	return value.substr(start, value.find_last_not_of(L" \t\r\n") - start + 1);
}

std::wstring StatusCode(HRESULT result)
{
	wchar_t status[12]{};
	swprintf_s(status, L"0x%08lx", static_cast<unsigned long>(result));
	return status;
}

LRESULT CALLBACK ButtonHover(HWND window, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR, DWORD_PTR)
{
	if (message == WM_MOUSEMOVE)
	{
		TRACKMOUSEEVENT event{sizeof(event), TME_LEAVE, window, 0};
		TrackMouseEvent(&event);
		InvalidateRect(window, nullptr, FALSE);
	}
	else if (message == WM_MOUSELEAVE)
	{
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

class RDActiveXModule final : public ATL::CAtlModuleT<RDActiveXModule>
{
};

class RDApplication
{
public:
	RDApplication() = default;
	int run(HINSTANCE instance, int showCommand);

private:
	RDApplication(const RDApplication &) = delete;
	RDApplication &operator=(const RDApplication &) = delete;
	static LRESULT CALLBACK WindowProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
	int pixels(int value) const;
	void redraw() const;
	bool createControls();
	HWND addButton(RDControlId id, UINT label, int x, int y, int width, int height);
	HWND addEdit(RDControlId id, int y, int width, UINT hint, DWORD style = 0);
	void openScreen(bool settings);
	void layoutScreen();
	int screenHeight() const;
	void showFeedback(const std::wstring &text, bool error = false);
	void saveSettings();
	void confirmRelayCertificate(const std::wstring &fingerprint);
	void primaryAction();
	void stop();
	void receiveTransport(LPARAM lParam);
	void receiveScreen(WPARAM wParam, LPARAM lParam);
	void copyCode();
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
	HWND m_address = nullptr;
	HWND m_key = nullptr;
	HWND m_fingerprint = nullptr;
	HWND m_transport = nullptr;
	HWND m_advanced = nullptr;
	HWND m_save = nullptr;
	HWND m_back = nullptr;
	HWND m_copy = nullptr;
	HFONT m_editFont = nullptr;
	float m_scale = 1;
	bool m_settingsOpen = false;
	bool m_advancedOpen = false;
	bool m_feedbackError = false;
	bool m_active = false;
	unsigned int m_generation = 0;
	unsigned int m_viewers = 0;
	rd::RDConnectionSettings m_settings;
	std::wstring m_feedback;
	std::unique_ptr<rd::RDConnection> m_connection;
	std::unique_ptr<rd::RDScreenHost> m_sharer;
	std::unique_ptr<rd::RDScreenViewer> m_viewer;
	std::wstring m_viewerConnectionDetails;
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
		SetWindowSubclass(button, ButtonHover, 1, 0);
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
		SendMessageW(edit, EM_SETLIMITTEXT, id == PairCodeId ? 64 : 512, 0);
		if (hint)
			SendMessageW(edit, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(Text(hint).c_str()));
	}
	return edit;
}

bool RDApplication::createControls()
{
	m_editFont = CreateFontW(-pixels(15), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
		OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
	m_code = addEdit(PairCodeId, CODE_Y, CODE_WIDTH, IS_HOST ? 0 : RID_CODE_ENTRY, IS_HOST ? ES_READONLY : 0);
	m_primary = addButton(ConnectButtonId, IS_HOST ? RID_SHARE : RID_CONNECT, ACTION_X, CODE_Y,
		ACTION_WIDTH, FIELD_HEIGHT);
	m_settingsButton = addButton(SettingsButtonId, RID_SETTINGS, ACTION_X, FOOTER_BUTTON_Y,
		ACTION_WIDTH, FOOTER_BUTTON_HEIGHT);
	m_address = addEdit(RelayAddressId, ADDRESS_Y, FORM_WIDTH, RID_ADDRESS_ENTRY);
	m_key = addEdit(ApiKeyId, KEY_Y, FORM_WIDTH, 0, ES_PASSWORD);
	m_fingerprint = addEdit(FingerprintId, FINGERPRINT_Y, FORM_WIDTH, RID_TLS_FINGERPRINT_HINT);
	if (IS_HOST)
		m_copy = addButton(CopyButtonId, RID_COPY, FORM_X, 174, 112, 32);
	else
	{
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
	m_advanced = addButton(AdvancedButtonId, RID_ADVANCED, FORM_X, FOOTER_BUTTON_Y, 112, FOOTER_BUTTON_HEIGHT);
	m_back = addButton(BackButtonId, RID_BACK, ACTION_X - 91, FOOTER_BUTTON_Y, 80, FOOTER_BUTTON_HEIGHT);
	m_save = addButton(SaveButtonId, RID_SAVE, ACTION_X, FOOTER_BUTTON_Y, ACTION_WIDTH, FOOTER_BUTTON_HEIGHT);
	if (!m_editFont || !m_code || !m_primary || !m_settingsButton || !m_address || !m_key || !m_save
		|| !m_back || !m_fingerprint || !m_advanced || (IS_HOST ? !m_copy : !m_transport))
		return false;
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
		SetWindowTextW(m_address, m_settings.m_address.c_str());
		SetWindowTextW(m_key, m_settings.m_apiKey.c_str());
		SetWindowTextW(m_fingerprint, m_settings.m_fingerprint.c_str());
		if (m_transport)
			SendMessageW(m_transport, CB_SETCURSEL, static_cast<WPARAM>(m_settings.m_transport), 0);
	}
	layoutScreen();
	SetFocus(settings ? m_address : IS_HOST ? m_primary : m_code);
}

int RDApplication::screenHeight() const
{
	if (!m_settingsOpen)
		return WINDOW_HEIGHT;
	return m_advancedOpen ? SETTINGS_HEIGHT : BASIC_SETTINGS_HEIGHT;
}

void RDApplication::layoutScreen()
{
	for (HWND control : {m_code, m_primary, m_settingsButton})
		ShowWindow(control, m_settingsOpen ? SW_HIDE : SW_SHOW);
	for (HWND control : {m_address, m_key, m_advanced, m_save, m_back})
		ShowWindow(control, m_settingsOpen ? SW_SHOW : SW_HIDE);
	ShowWindow(m_fingerprint, m_advancedOpen ? SW_SHOW : SW_HIDE);
	if (m_transport)
		ShowWindow(m_transport, m_advancedOpen ? SW_SHOW : SW_HIDE);
	SetLabel(m_advanced, m_advancedOpen ? RID_ADVANCED_HIDE : RID_ADVANCED);
	const int extra = screenHeight() - WINDOW_HEIGHT;
	for (HWND control : {m_settingsButton, m_save})
		MoveWindow(control, pixels(ACTION_X), pixels(FOOTER_BUTTON_Y + extra),
			pixels(ACTION_WIDTH), pixels(FOOTER_BUTTON_HEIGHT), TRUE);
	MoveWindow(m_back, pixels(ACTION_X - 91), pixels(FOOTER_BUTTON_Y + extra),
		pixels(80), pixels(FOOTER_BUTTON_HEIGHT), TRUE);
	MoveWindow(m_advanced, pixels(FORM_X), pixels(FOOTER_BUTTON_Y + extra),
		pixels(112), pixels(FOOTER_BUTTON_HEIGHT), TRUE);
	RECT size{0, 0, pixels(WINDOW_WIDTH), pixels(WINDOW_HEIGHT + extra)};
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
	m_feedback = text;
	m_feedbackError = error;
	redraw();
}

void RDApplication::saveSettings()
{
	auto settings = m_settings;
	settings.m_address = Trim(ReadEdit(m_address));
	settings.m_apiKey = Trim(ReadEdit(m_key));
	settings.m_fingerprint = Trim(ReadEdit(m_fingerprint));
	if (m_transport)
	{
		const auto selection = SendMessageW(m_transport, CB_GETCURSEL, 0, 0);
		if (selection != CB_ERR)
			settings.m_transport = static_cast<rd::RDTransportPreference>(selection);
	}
	auto &fingerprint = settings.m_fingerprint;
	fingerprint.erase(std::remove_if(fingerprint.begin(), fingerprint.end(), [](wchar_t character) {
		return character == L':' || character == L' ' || character == L'\t'
			|| character == L'\r' || character == L'\n';
	}), fingerprint.end());
	if (settings.m_address != m_settings.m_address
		&& CompareStringOrdinal(fingerprint.c_str(), -1, m_settings.m_fingerprint.c_str(), -1, TRUE) == CSTR_EQUAL)
		fingerprint.clear();
	if (!fingerprint.empty() && (fingerprint.size() != 64
		|| fingerprint.find_first_not_of(L"0123456789abcdefABCDEF") != std::wstring::npos))
	{
		m_advancedOpen = true;
		layoutScreen();
		SetFocus(m_fingerprint);
		showFeedback(Text(RID_TLS_FINGERPRINT_INVALID), true);
		return;
	}
	if (settings.m_address.empty())
		fingerprint.clear();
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
	if (!rd::SavePreferences(IS_HOST, settings))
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
		if (code.empty() || code.size() != 8 || code.find_first_not_of(L"0123456789") != std::wstring::npos)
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
	std::wstring invitation;
	std::wstring listenAddress;
	unsigned short port = 0;
	if (IS_HOST)
	{
		m_sharer = std::make_unique<rd::RDScreenHost>();
		const HRESULT result = m_sharer->start(m_window, invitation, listenAddress, port);
		if (FAILED(result))
		{
			m_sharer.reset();
			showFeedback(Text(RID_SCREEN_FAILED) + L" (" + StatusCode(result) + L")", true);
			return;
		}
	}
	m_connection = std::make_unique<rd::RDConnection>(m_window, ++m_generation, m_settings);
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
	if (!rd::SavePreferences(IS_HOST, settings))
	{
		showFeedback(Text(RID_CONFIG_SAVE_FAILED), true);
		return;
	}
	m_settings = std::move(settings);
	primaryAction();
}

void RDApplication::receiveTransport(LPARAM lParam)
{
	const std::unique_ptr<rd::RDTransportEvent> event(reinterpret_cast<rd::RDTransportEvent *>(lParam));
	if (event->m_generation != m_generation)
		return;
	switch (event->m_state)
	{
	case rd::RDTransportState::Registered:
		SetWindowTextW(m_code, event->m_value.c_str());
		m_active = true;
		showFeedback(Text(RID_WAITING_VIEWERS));
		updateButtons();
		break;
	case rd::RDTransportState::ViewerReady:
	{
		const wchar_t *protocol = event->m_transport == rd::RDTransport::Kcp ? L"KCP (UDP)" : L"TCP";
		m_viewerConnectionDetails = std::wstring(L"   |   ") + protocol + L"   |   "
			+ Text(RID_VIEWER_RELAY) + L" " + m_settings.m_address;
		m_viewer = std::make_unique<rd::RDScreenViewer>();
		const HRESULT result = m_viewer->open(m_window, m_instance, Text(RID_VIEWER_TITLE), event->m_value,
			Text(RID_VIEWER_CONNECTING) + m_viewerConnectionDetails);
		if (FAILED(result))
		{
			stop();
			showFeedback(Text(RID_SCREEN_FAILED) + L" (" + StatusCode(result) + L")", true);
		}
		else
		{
			m_viewer->setFullscreenStatus(event->m_transport == rd::RDTransport::Kcp ? L"KCP" : L"TCP", [this] {
				return m_connection ? m_connection->relayLatencyMilliseconds() : 0;
			});
			showFeedback(Text(RID_OPENING));
		}
		break;
	}
	case rd::RDTransportState::CertificateConfirmation:
		stop();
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
	const auto code = ReadEdit(m_code);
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
			showFeedback(Text(RID_COPIED));
		}
	}
	if (memory)
		GlobalFree(memory);
	CloseClipboard();
}

void RDApplication::updateButtons()
{
	const UINT label = !m_connection ? (IS_HOST ? RID_SHARE : RID_CONNECT)
		: !m_active ? RID_CANCEL : IS_HOST ? RID_STOP_SHARE : RID_DISCONNECT;
	SetLabel(m_primary, label);
	EnableWindow(m_settingsButton, !m_connection);
	SendMessageW(m_code, EM_SETREADONLY, IS_HOST || m_connection != nullptr, 0);
	if (m_copy)
		ShowWindow(m_copy, m_active && !m_settingsOpen ? SW_SHOW : SW_HIDE);
}

void RDApplication::command(WPARAM wParam)
{
	const auto id = static_cast<RDControlId>(LOWORD(wParam));
	const WORD notification = HIWORD(wParam);
	if (id == PairCodeId || id == RelayAddressId || id == ApiKeyId || id == FingerprintId)
	{
		if (notification == EN_CHANGE)
			m_feedback.clear();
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
	case AdvancedButtonId:
		m_advancedOpen = !m_advancedOpen;
		m_feedback.clear();
		layoutScreen();
		SetFocus(m_advancedOpen ? m_fingerprint : m_advanced);
		break;
	case BackButtonId: openScreen(false); break;
	case CopyButtonId: copyCode(); break;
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
	const int footerY = FOOTER_Y + screenHeight() - WINDOW_HEIGHT;
	graphics.FillRectangle(&background, 0, footerY, WINDOW_WIDTH, WINDOW_HEIGHT - FOOTER_Y);
	ui::stroke(graphics, 0, static_cast<float>(footerY), WINDOW_WIDTH,
		static_cast<float>(footerY), ui::separator);
	if (!m_settingsOpen)
	{
		const bool configured = !m_settings.m_address.empty();
		const auto status = configured ? Text(RID_CONFIGURED) + m_settings.m_address : Text(RID_UNCONFIGURED);
		ui::dot(graphics, FORM_X + 3, 264, 3, configured ? ui::action : Gdiplus::Color(119, 129, 145));
		ui::text(graphics, status.c_str(), {FORM_X + 13, 250, CODE_WIDTH - 13, 28}, 13, ui::muted);
	}
}

void RDApplication::drawForm(Gdiplus::Graphics &graphics) const
{
	const HWND focus = GetFocus();
	if (m_settingsOpen)
	{
		ui::text(graphics, Text(RID_SETTINGS).c_str(), {FORM_X, 16, FORM_WIDTH, 36}, 25, ui::ink, true);
		ui::text(graphics, Text(RID_RELAY_ADDRESS).c_str(), {FORM_X, 58, FORM_WIDTH, 22}, 14, ui::ink);
		drawField(graphics, ADDRESS_Y, FORM_WIDTH, focus == m_address);
		ui::text(graphics, Text(RID_KEY).c_str(), {FORM_X, 128, FORM_WIDTH, 22}, 14, ui::ink);
		drawField(graphics, KEY_Y, FORM_WIDTH, focus == m_key);
		if (m_advancedOpen)
		{
			ui::text(graphics, Text(RID_TLS_FINGERPRINT).c_str(), {FORM_X, 198, FORM_WIDTH, 22}, 14, ui::ink);
			drawField(graphics, FINGERPRINT_Y, FORM_WIDTH, focus == m_fingerprint);
			if (!IS_HOST)
				ui::text(graphics, Text(RID_TRANSPORT).c_str(), {FORM_X, 266, FORM_WIDTH, 22}, 14, ui::ink);
		}
	}
	else
	{
		ui::text(graphics, Text(IS_HOST ? RID_SHARE_HEADING : RID_CONNECT_HEADING).c_str(),
			{FORM_X, 24, FORM_WIDTH, 40}, 29, ui::ink, true);
		ui::text(graphics, Text(IS_HOST ? RID_SHARE_HINT : RID_CONNECT_HINT).c_str(),
			{FORM_X, 66, FORM_WIDTH, 25}, 14, ui::muted);
		ui::text(graphics, Text(RID_CODE).c_str(), {FORM_X, 99, FORM_WIDTH, 22}, 14, ui::ink);
		drawField(graphics, CODE_Y, CODE_WIDTH, focus == m_code);
	}
	if (!m_feedback.empty())
	{
		const auto foreground = m_feedbackError ? ui::danger : ui::muted;
		const float x = IS_HOST && m_active ? FORM_X + 124.0f : static_cast<float>(FORM_X);
		const float y = m_settingsOpen ? static_cast<float>(screenHeight() - 94) : 176.0f;
		ui::text(graphics, m_feedback.c_str(), {x, y, WINDOW_WIDTH - FORM_X - x, 27}, 13, foreground);
	}
}

void RDApplication::drawButton(const DRAWITEMSTRUCT &item) const
{
	const auto id = static_cast<RDControlId>(item.CtlID);
	POINT mouse{};
	GetCursorPos(&mouse);
	const bool over = WindowFromPoint(mouse) == item.hwndItem;
	const bool pressed = (item.itemState & ODS_SELECTED) != 0;
	const bool disabled = (item.itemState & ODS_DISABLED) != 0;
	const bool focused = (item.itemState & ODS_FOCUS) != 0 && (item.itemState & ODS_NOFOCUSRECT) == 0;
	const float width = static_cast<float>(item.rcItem.right) / m_scale;
	const float height = static_cast<float>(item.rcItem.bottom) / m_scale;
	const bool primary = id == ConnectButtonId || id == SaveButtonId;
	const Gdiplus::Color primaryFill = pressed ? Gdiplus::Color(27, 57, 119)
		: over ? Gdiplus::Color(34, 68, 138) : ui::action;
	const Gdiplus::Color neutralFill = pressed ? Gdiplus::Color(228, 234, 243)
		: over ? Gdiplus::Color(247, 249, 252) : ui::white;
	{
		Gdiplus::Graphics graphics(item.hDC);
		graphics.Clear(id == ConnectButtonId || id == CopyButtonId ? ui::paper : ui::footer);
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
	HDC buffer = CreateCompatibleDC(target);
	HBITMAP bitmap = CreateCompatibleBitmap(target, rectangle.right, rectangle.bottom);
	const bool buffered = buffer && bitmap;
	HGDIOBJ previous = buffered ? SelectObject(buffer, bitmap) : nullptr;
	{
		Gdiplus::Graphics graphics(buffered ? buffer : target);
		graphics.Clear(ui::paper);
		ConfigureDrawing(graphics, m_scale);
		drawFooter(graphics);
		drawForm(graphics);
	}
	if (buffered)
	{
		BitBlt(target, 0, 0, rectangle.right, rectangle.bottom, buffer, 0, 0, SRCCOPY);
		SelectObject(buffer, previous);
	}
	if (bitmap)
		DeleteObject(bitmap);
	if (buffer)
		DeleteDC(buffer);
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
	case WM_DRAWITEM: application->drawButton(*reinterpret_cast<const DRAWITEMSTRUCT *>(lParam)); return TRUE;
	case WM_COMMAND: application->command(wParam); return 0;
	case rd::TRANSPORT_EVENT: application->receiveTransport(lParam); return 0;
	case rd::SCREEN_EVENT: application->receiveScreen(wParam, lParam); return 0;
	case WM_CTLCOLOREDIT:
	case WM_CTLCOLORSTATIC:
	{
		const HDC dc = reinterpret_cast<HDC>(wParam);
		SetTextColor(dc, RGB(ui::ink.GetR(), ui::ink.GetG(), ui::ink.GetB()));
		SetBkColor(dc, RGB(255, 255, 255));
		return reinterpret_cast<LRESULT>(GetStockObject(WHITE_BRUSH));
	}
	case WM_DESTROY:
	{
		application->stop();
		MSG queued{};
		while (PeekMessageW(&queued, window, rd::TRANSPORT_EVENT, rd::TRANSPORT_EVENT, PM_REMOVE))
			application->receiveTransport(queued.lParam);
		if (application->m_editFont)
			DeleteObject(application->m_editFont);
		PostQuitMessage(0);
		return 0;
	}
	default: return DefWindowProcW(window, message, wParam, lParam);
	}
}

int RDApplication::run(HINSTANCE instance, int showCommand)
{
	m_instance = instance;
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
	const int height = pixels(WINDOW_HEIGHT) + frameHeight;
	HWND window = CreateWindowExW(extendedStyle, APP_CLASS,
		Text(IS_HOST ? RID_HOST_TITLE : RID_CONTROLLER_TITLE).c_str(), style,
		work.left + (work.right - work.left - width) / 2, work.top + (work.bottom - work.top - height) / 2,
		width, height, nullptr, nullptr, instance, this);
	if (!window)
		return 1;
	const COLORREF caption = RGB(ui::footer.GetR(), ui::footer.GetG(), ui::footer.GetB());
	DwmSetWindowAttribute(window, DWMWA_CAPTION_COLOR, &caption, sizeof(caption));
	ShowWindow(window, showCommand);
	UpdateWindow(window);
	SetFocus(IS_HOST ? m_primary : m_code);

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

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCommand)
{
	WSADATA network{};
	if (WSAStartup(MAKEWORD(2, 2), &network) != 0)
		return 1;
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
			result = application.run(instance, showCommand);
		}
		Gdiplus::GdiplusShutdown(token);
	}
	if (SUCCEEDED(ole))
		OleUninitialize();
	WSACleanup();
	return result;
}
