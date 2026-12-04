// File: screen.cpp
// Author: Codex, 2026-11-18
// Purpose: Windows Desktop Sharing and ActiveX viewer ownership.
// Copyright: Remote Desk project contributors.

#include "screen.h"

#include <atlhost.h>
#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <atomic>
#include <functional>
#include <regex>

#include "resources.h"

namespace rd
{
namespace
{

constexpr wchar_t VIEWER_CLASS[] = L"RemoteDesk.Viewer";
constexpr wchar_t FULLSCREEN_BANNER_CLASS[] = L"RemoteDesk.FullscreenBanner";
constexpr int FULLSCREEN_BUTTON = 301;
constexpr int EXIT_FULLSCREEN_BUTTON = 302;
constexpr int FULLSCREEN_HOTKEY = 1;
constexpr UINT_PTR FULLSCREEN_TIMER = 1;
constexpr UINT REMOTE_SIZE_CHANGED = WM_APP + 1;
constexpr int BANNER_ANIMATION_MS = 160;

void SetButtonLabel(HWND button, HINSTANCE instance, UINT resource)
{
	wchar_t label[48]{};
	LoadStringW(instance, resource, label, ARRAYSIZE(label));
	SetWindowTextW(button, label);
}

class RDEventSink final : public IDispatch
{
public:
	explicit RDEventSink(std::function<void(DISPID, const DISPPARAMS &)> handler)
		: m_handler(std::move(handler))
	{
	}

	virtual HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **result) override
	{
		if (!result)
			return E_POINTER;
		*result = nullptr;
		if (iid != __uuidof(IUnknown) && iid != __uuidof(IDispatch) && iid != __uuidof(_IRDPSessionEvents))
			return E_NOINTERFACE;
		*result = static_cast<IDispatch *>(this);
		AddRef();
		return S_OK;
	}

	virtual ULONG STDMETHODCALLTYPE AddRef() override
	{
		return ++m_references;
	}

	virtual ULONG STDMETHODCALLTYPE Release() override
	{
		const ULONG references = --m_references;
		if (references == 0)
			delete this;
		return references;
	}

	virtual HRESULT STDMETHODCALLTYPE GetTypeInfoCount(UINT *count) override
	{
		if (!count)
			return E_POINTER;
		*count = 0;
		return S_OK;
	}

	virtual HRESULT STDMETHODCALLTYPE GetTypeInfo(UINT, LCID, ITypeInfo **) override
	{
		return E_NOTIMPL;
	}

	virtual HRESULT STDMETHODCALLTYPE GetIDsOfNames(REFIID, LPOLESTR *, UINT, LCID, DISPID *) override
	{
		return E_NOTIMPL;
	}

	virtual HRESULT STDMETHODCALLTYPE Invoke(DISPID eventId, REFIID, LCID, WORD,
		DISPPARAMS *parameters, VARIANT *, EXCEPINFO *, UINT *) override
	{
		const DISPPARAMS empty{};
		m_handler(eventId, parameters ? *parameters : empty);
		return S_OK;
	}

private:
	virtual ~RDEventSink() = default;
	std::atomic<ULONG> m_references{1};
	std::function<void(DISPID, const DISPPARAMS &)> m_handler;
};

HRESULT Subscribe(IUnknown *source, std::function<void(DISPID, const DISPPARAMS &)> handler,
	ATL::CComPtr<IConnectionPoint> &events, DWORD &cookie)
{
	ATL::CComPtr<IConnectionPointContainer> container;
	HRESULT result = source->QueryInterface(IID_PPV_ARGS(&container));
	if (SUCCEEDED(result))
		result = container->FindConnectionPoint(__uuidof(_IRDPSessionEvents), &events);
	if (FAILED(result))
		return result;
	ATL::CComPtr<IDispatch> listener;
	listener.Attach(new RDEventSink(std::move(handler)));
	return events->Advise(listener, &cookie);
}

bool ReadLocalListener(const std::wstring &invitation, std::wstring &listenAddress, unsigned short &listenPort)
{
	const std::wregex listener(LR"(<L\b[^>]*/>)");
	const std::wregex number(LR"port(\bP="([0-9]{1,5})")port");
	const std::wregex name(LR"host(\bN="([^"]+)")host");
	for (std::wsregex_iterator item(invitation.begin(), invitation.end(), listener), end; item != end; ++item)
	{
		const auto value = item->str();
		std::wsmatch portMatch, nameMatch;
		if (!std::regex_search(value, portMatch, number) || !std::regex_search(value, nameMatch, name))
			continue;
		const auto address = nameMatch[1].str();
		IN_ADDR ipv4{};
		if (InetPtonW(AF_INET, address.c_str(), &ipv4) != 1)
			continue;
		unsigned long port = 0;
		for (wchar_t digit : portMatch[1].str())
			port = port * 10 + digit - L'0';
		if (port < 1 || port > 65535)
			continue;
		listenAddress = address;
		listenPort = static_cast<unsigned short>(port);
		return true;
	}
	return false;
}

IUnknown *EventObject(const DISPPARAMS &parameters)
{
	if (parameters.cArgs != 1)
		return nullptr;
	const auto &arg = parameters.rgvarg[0];
	if (arg.vt == VT_DISPATCH)
		return arg.pdispVal;
	if (arg.vt == VT_UNKNOWN)
		return arg.punkVal;
	return nullptr;
}

} // namespace

RDScreenHost::~RDScreenHost()
{
	stop();
}

HRESULT RDScreenHost::start(HWND parent, std::wstring &invitation, std::wstring &listenAddress,
	unsigned short &port)
{
	m_parent = parent;
	HRESULT result = m_session.CoCreateInstance(__uuidof(RDPSession), nullptr, CLSCTX_INPROC_SERVER);
	if (FAILED(result))
		return result;
	ATL::CComPtr<IRDPSRAPISessionProperties> properties;
	result = m_session->get_Properties(&properties);
	if (SUCCEEDED(result))
		result = properties->put_Property(ATL::CComBSTR(L"PortProtocol"), ATL::CComVariant(static_cast<long>(AF_INET)));
	if (SUCCEEDED(result))
	{
		result = Subscribe(m_session, [this](DISPID id, const DISPPARAMS &args) { onEvent(id, args); },
			m_events, m_cookie);
	}
	if (SUCCEEDED(result))
	{
		result = m_session->Open();
		m_started = SUCCEEDED(result);
	}
	ATL::CComPtr<IRDPSRAPIInvitationManager> invitations;
	if (SUCCEEDED(result))
		result = m_session->get_Invitations(&invitations);
	ATL::CComPtr<IRDPSRAPIInvitation> entry;
	if (SUCCEEDED(result))
		result = invitations->CreateInvitation(nullptr, ATL::CComBSTR(L"RemoteDesk"), ATL::CComBSTR(L""), 8, &entry);
	ATL::CComBSTR value;
	if (SUCCEEDED(result))
		result = entry->get_ConnectionString(&value);
	if (SUCCEEDED(result))
	{
		invitation.assign(value, value.Length());
		if (!ReadLocalListener(invitation, listenAddress, port))
			result = E_FAIL;
	}
	if (FAILED(result))
		stop();
	return result;
}

void RDScreenHost::stop()
{
	if (m_events && m_cookie)
		m_events->Unadvise(m_cookie);
	m_cookie = 0;
	m_events.Release();
	m_attendees.clear();
	if (m_started)
		m_session->Close();
	m_started = false;
	m_session.Release();
}

void RDScreenHost::onEvent(DISPID eventId, const DISPPARAMS &parameters)
{
	IUnknown *object = EventObject(parameters);
	if (!object)
		return;
	ATL::CComPtr<IRDPSRAPIAttendee> attendee;
	if (eventId == DISPID_RDPSRAPI_EVENT_ON_ATTENDEE_CONNECTED)
	{
		if (SUCCEEDED(object->QueryInterface(IID_PPV_ARGS(&attendee))))
			m_attendees.push_back(attendee);
	}
	else if (eventId == DISPID_RDPSRAPI_EVENT_ON_ATTENDEE_DISCONNECTED)
	{
		ATL::CComPtr<IRDPSRAPIAttendeeDisconnectInfo> details;
		if (FAILED(object->QueryInterface(IID_PPV_ARGS(&details))) || FAILED(details->get_Attendee(&attendee)))
			return;
		long id = 0;
		if (FAILED(attendee->get_Id(&id)))
			return;
		m_attendees.erase(std::remove_if(m_attendees.begin(), m_attendees.end(), [id](const auto &candidate) {
			long other = 0;
			return SUCCEEDED(candidate->get_Id(&other)) && other == id;
		}), m_attendees.end());
	}
	else
	{
		return;
	}
	grantControl();
}

void RDScreenHost::grantControl()
{
	for (size_t index = 0; index < m_attendees.size(); ++index)
		m_attendees[index]->put_ControlLevel(index == 0 ? CTRL_LEVEL_INTERACTIVE : CTRL_LEVEL_VIEW);
	PostMessageW(m_parent, SCREEN_EVENT, DISPID_RDPSRAPI_EVENT_ON_ATTENDEE_CONNECTED,
		static_cast<LPARAM>(m_attendees.size()));
}

RDScreenViewer::~RDScreenViewer()
{
	close();
}

HRESULT RDScreenViewer::open(HWND parent, HINSTANCE instance, const std::wstring &title,
	const std::wstring &invitation, const std::wstring &connectionInfo)
{
	m_parent = parent;
	if (!ATL::AtlAxWinInit())
		return E_FAIL;
	WNDCLASSW style{};
	style.lpfnWndProc = WindowProcedure;
	style.hInstance = instance;
	style.hCursor = LoadCursorW(nullptr, IDC_ARROW);
	style.hbrBackground = GetSysColorBrush(COLOR_3DFACE);
	style.lpszClassName = VIEWER_CLASS;
	if (!RegisterClassW(&style) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
		return HRESULT_FROM_WIN32(GetLastError());
	m_frame = CreateWindowExW(0, VIEWER_CLASS, title.c_str(), WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
		CW_USEDEFAULT, CW_USEDEFAULT, 1056, 728, parent, nullptr, instance, this);
	if (!m_frame)
		return HRESULT_FROM_WIN32(GetLastError());
	const HDC device = GetDC(m_frame);
	if (device)
	{
		const int dpi = GetDeviceCaps(device, LOGPIXELSY);
		m_infoHeight = MulDiv(m_infoHeight, dpi, 96);
		m_infoInset = MulDiv(m_infoInset, dpi, 96);
		m_buttonWidth = MulDiv(m_buttonWidth, dpi, 96);
		m_edgeHeight = std::max(1, MulDiv(m_edgeHeight, dpi, 96));
		m_bannerWidth = MulDiv(m_bannerWidth, dpi, 96);
		m_bannerHeight = MulDiv(m_bannerHeight, dpi, 96);
		ReleaseDC(m_frame, device);
	}
	m_info = CreateWindowExW(0, L"STATIC", connectionInfo.c_str(),
		WS_CHILD | WS_VISIBLE | SS_CENTERIMAGE | SS_ENDELLIPSIS | SS_NOPREFIX,
		0, 0, 0, 0, m_frame, nullptr, instance, nullptr);
	if (!m_info)
	{
		const auto error = HRESULT_FROM_WIN32(GetLastError());
		close();
		return error;
	}
	SendMessageW(m_info, WM_SETFONT, reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), FALSE);
	wchar_t classId[40]{};
	StringFromGUID2(__uuidof(RDPViewer), classId, ARRAYSIZE(classId));
	m_control = CreateWindowExW(0, _T(ATLAXWIN_CLASS), classId, WS_CHILD | WS_VISIBLE | WS_TABSTOP,
		0, 0, 0, 0, m_frame, nullptr, instance, nullptr);
	HRESULT result = m_control ? S_OK : HRESULT_FROM_WIN32(GetLastError());
	if (SUCCEEDED(result))
	{
		m_fullscreenButton = CreateWindowExW(0, L"BUTTON", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
			0, 0, 0, 0, m_frame, reinterpret_cast<HMENU>(static_cast<INT_PTR>(FULLSCREEN_BUTTON)), instance, nullptr);
		if (m_fullscreenButton)
		{
			SetButtonLabel(m_fullscreenButton, instance, RID_VIEWER_FULLSCREEN);
			SendMessageW(m_fullscreenButton, WM_SETFONT, reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), FALSE);
		}
		else
		{
			result = HRESULT_FROM_WIN32(GetLastError());
		}
	}
	if (SUCCEEDED(result) && !createFullscreenBanner(instance))
		result = E_FAIL;
	layout();
	ATL::CComPtr<IUnknown> control;
	if (SUCCEEDED(result))
		result = ATL::AtlAxGetControl(m_control, &control);
	if (SUCCEEDED(result))
		result = control->QueryInterface(IID_PPV_ARGS(&m_viewer));
	if (SUCCEEDED(result))
	{
		result = Subscribe(m_viewer, [this](DISPID id, const DISPPARAMS &parameters) {
			if (id == DISPID_RDPSRAPI_EVENT_ON_SHARED_DESKTOP_SETTINGS_CHANGED)
			{
				// IDispatch supplies the arguments in reverse order: color depth, height, width.
				if (parameters.cArgs == 3 && parameters.rgvarg[2].vt == VT_I4 && parameters.rgvarg[1].vt == VT_I4)
				{
					const LONG width = parameters.rgvarg[2].lVal;
					const LONG height = parameters.rgvarg[1].lVal;
					if (width > 0 && height > 0)
						PostMessageW(m_frame, REMOTE_SIZE_CHANGED, static_cast<WPARAM>(width), height);
				}
				return;
			}
			PostMessageW(m_parent, SCREEN_EVENT, static_cast<WPARAM>(id), 0);
		}, m_events, m_cookie);
	}
	if (SUCCEEDED(result))
	{
		m_viewer->put_SmartSizing(VARIANT_TRUE);
		result = m_viewer->Connect(ATL::CComBSTR(invitation.c_str()), ATL::CComBSTR(L"RemoteDesk"), ATL::CComBSTR(L""));
	}
	if (FAILED(result))
	{
		close();
		return result;
	}
	ShowWindow(m_frame, SW_SHOW);
	SetFocus(m_control);
	return S_OK;
}

void RDScreenViewer::setConnectionInfo(const std::wstring &connectionInfo)
{
	SetWindowTextW(m_info, connectionInfo.c_str());
}

void RDScreenViewer::setFullscreenStatus(const std::wstring &protocol, std::function<unsigned long()> readLatency)
{
	m_protocol = protocol;
	m_readLatency = std::move(readLatency);
}

bool RDScreenViewer::createFullscreenBanner(HINSTANCE instance)
{
	WNDCLASSW style{};
	style.lpfnWndProc = BannerProcedure;
	style.hInstance = instance;
	style.hCursor = LoadCursorW(nullptr, IDC_ARROW);
	style.hbrBackground = GetSysColorBrush(COLOR_3DFACE);
	style.lpszClassName = FULLSCREEN_BANNER_CLASS;
	if (!RegisterClassW(&style) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
		return false;
	m_fullscreenBanner = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, FULLSCREEN_BANNER_CLASS, nullptr,
		WS_POPUP | WS_CLIPCHILDREN,
		0, 0, 0, 0, m_frame, nullptr, instance, nullptr);
	if (!m_fullscreenBanner)
		return false;
	m_fullscreenStatus = CreateWindowExW(0, L"STATIC", nullptr,
		WS_CHILD | WS_VISIBLE | SS_CENTERIMAGE | SS_ENDELLIPSIS | SS_NOPREFIX,
		0, 0, 0, 0, m_fullscreenBanner, nullptr, instance, nullptr);
	m_exitFullscreenButton = CreateWindowExW(0, L"BUTTON", nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP,
		0, 0, 0, 0, m_fullscreenBanner, reinterpret_cast<HMENU>(static_cast<INT_PTR>(EXIT_FULLSCREEN_BUTTON)),
		instance, nullptr);
	if (!m_fullscreenStatus || !m_exitFullscreenButton)
		return false;
	const auto font = reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT));
	SendMessageW(m_fullscreenStatus, WM_SETFONT, font, FALSE);
	SendMessageW(m_exitFullscreenButton, WM_SETFONT, font, FALSE);
	SetButtonLabel(m_exitFullscreenButton, instance, RID_VIEWER_EXIT_FULLSCREEN);
	return true;
}

LRESULT CALLBACK RDScreenViewer::BannerProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
	if (message == WM_COMMAND && LOWORD(wParam) == EXIT_FULLSCREEN_BUTTON && HIWORD(wParam) == BN_CLICKED)
		return SendMessageW(GetWindow(window, GW_OWNER), message, wParam, lParam);
	if (message == WM_MOUSEACTIVATE)
		return MA_NOACTIVATE;
	return DefWindowProcW(window, message, wParam, lParam);
}

bool RDScreenViewer::handleShortcut(const MSG &message)
{
	if (!m_frame || message.wParam != VK_F11
		|| (message.message != WM_KEYDOWN && message.message != WM_KEYUP)
		|| (message.hwnd != m_frame && !IsChild(m_frame, message.hwnd)
			&& message.hwnd != m_fullscreenBanner && !IsChild(m_fullscreenBanner, message.hwnd)))
		return false;
	if (message.message == WM_KEYDOWN && (message.lParam & (1L << 30)) == 0)
		toggleFullscreen();
	return true;
}

void RDScreenViewer::toggleFullscreen()
{
	if (m_fullscreen)
	{
		m_fullscreen = false;
		KillTimer(m_frame, FULLSCREEN_TIMER);
		m_bannerProgress = 0;
		ShowWindow(m_fullscreenBanner, SW_HIDE);
		SetWindowLongPtrW(m_frame, GWL_STYLE, m_windowStyle);
		SetWindowPlacement(m_frame, &m_windowPlacement);
		SetWindowPos(m_frame, m_wasTopmost ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
		ShowWindow(m_info, SW_SHOWNA);
		ShowWindow(m_fullscreenButton, SW_SHOWNA);
	}
	else
	{
		MONITORINFO monitor{sizeof(MONITORINFO)};
		if (!GetWindowPlacement(m_frame, &m_windowPlacement)
			|| !GetMonitorInfoW(MonitorFromWindow(m_frame, MONITOR_DEFAULTTONEAREST), &monitor))
			return;
		m_windowStyle = GetWindowLongPtrW(m_frame, GWL_STYLE);
		m_wasTopmost = (GetWindowLongPtrW(m_frame, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
		m_fullscreen = true;
		if (IsZoomed(m_frame))
			ShowWindow(m_frame, SW_RESTORE);
		ShowWindow(m_info, SW_HIDE);
		ShowWindow(m_fullscreenButton, SW_HIDE);
		const auto style = GetWindowLongPtrW(m_frame, GWL_STYLE);
		SetWindowLongPtrW(m_frame, GWL_STYLE, (style & ~WS_OVERLAPPEDWINDOW) | WS_POPUP);
		const auto &bounds = monitor.rcMonitor;
		SetWindowPos(m_frame, HWND_TOPMOST, bounds.left, bounds.top, bounds.right - bounds.left,
			bounds.bottom - bounds.top, SWP_NOACTIVATE | SWP_FRAMECHANGED);
		m_bannerTick = GetTickCount64();
		m_nextLatencyRead = 0;
		SetTimer(m_frame, FULLSCREEN_TIMER, 16, nullptr);
	}
	layout();
	SetFocus(m_control);
}

void RDScreenViewer::layoutFullscreenBanner(int clientWidth)
{
	const int width = std::min(clientWidth, m_bannerWidth);
	const int buttonWidth = std::min(m_buttonWidth, width / 2);
	const int buttonLeft = std::max(0, width - buttonWidth - m_infoInset);
	const int buttonInset = (m_bannerHeight - m_infoHeight) / 2;
	const double remaining = 1.0 - static_cast<double>(m_bannerProgress) / BANNER_ANIMATION_MS;
	const int top = -static_cast<int>(m_bannerHeight * remaining * remaining * remaining + 0.5);
	POINT origin{(clientWidth - width) / 2, top};
	ClientToScreen(m_frame, &origin);
	// Clip the portion above the viewer so the slide stays on its own monitor.
	HRGN visible = top < 0 ? CreateRectRgn(0, -top, width, m_bannerHeight) : nullptr;
	if (!SetWindowRgn(m_fullscreenBanner, visible, TRUE) && visible)
		DeleteObject(visible);
	SetWindowPos(m_fullscreenBanner, HWND_TOPMOST, origin.x, origin.y, width, m_bannerHeight, SWP_NOACTIVATE);
	MoveWindow(m_fullscreenStatus, m_infoInset, 0, std::max(0, buttonLeft - 2 * m_infoInset), m_bannerHeight, TRUE);
	MoveWindow(m_exitFullscreenButton, buttonLeft, buttonInset, buttonWidth, m_infoHeight, TRUE);
}

void RDScreenViewer::updateFullscreenBanner()
{
	RECT area{};
	GetClientRect(m_frame, &area);
	const int width = std::min(static_cast<int>(area.right), m_bannerWidth);
	const int left = (area.right - width) / 2;
	const HWND foreground = GetForegroundWindow();
	const bool viewerActive = foreground == m_frame || foreground == m_fullscreenBanner;
	// The native button can activate its popup and capture the mouse until the click completes.
	const bool pressingExit = GetCapture() == m_exitFullscreenButton;
	POINT cursor{};
	const bool cursorInBanner = GetCursorPos(&cursor) && ScreenToClient(m_frame, &cursor)
		&& cursor.x >= left && cursor.x < left + width && cursor.y >= 0
		&& cursor.y < (m_bannerProgress > 0 ? m_bannerHeight : m_edgeHeight);
	const bool reveal = pressingExit || (viewerActive && cursorInBanner);
	const auto now = GetTickCount64();
	const int elapsed = static_cast<int>(std::min<ULONGLONG>(now - m_bannerTick, BANNER_ANIMATION_MS));
	m_bannerTick = now;
	const int progress = viewerActive || pressingExit
		? std::clamp(m_bannerProgress + (reveal ? elapsed : -elapsed), 0, BANNER_ANIMATION_MS) : 0;
	if (reveal && (m_bannerProgress == 0 || now >= m_nextLatencyRead))
	{
		const auto latency = m_readLatency ? m_readLatency() : 0;
		wchar_t label[24]{};
		const auto instance = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(m_frame, GWLP_HINSTANCE));
		LoadStringW(instance, RID_VIEWER_RELAY_LATENCY, label, ARRAYSIZE(label));
		const auto value = latency ? std::to_wstring(latency) + L" ms" : L"\u2014";
		const auto status = std::wstring(label) + L" " + value + L"   |   " + m_protocol;
		SetWindowTextW(m_fullscreenStatus, status.c_str());
		m_nextLatencyRead = now + 1000;
	}
	if (progress != m_bannerProgress)
	{
		const bool wasVisible = m_bannerProgress > 0;
		m_bannerProgress = progress;
		layoutFullscreenBanner(area.right);
		if (wasVisible != (progress > 0))
			ShowWindow(m_fullscreenBanner, progress > 0 ? SW_SHOWNA : SW_HIDE);
	}
}

void RDScreenViewer::layout()
{
	RECT area{};
	GetClientRect(m_frame, &area);
	const int width = static_cast<int>(area.right);
	const int height = static_cast<int>(area.bottom);
	if (m_info)
		MoveWindow(m_info, m_infoInset, 0, std::max(0, width - 3 * m_infoInset - m_buttonWidth), m_infoHeight, TRUE);
	if (m_control)
	{
		const int top = m_fullscreen ? 0 : m_infoHeight;
		const int availableHeight = std::max(0, height - top);
		int viewWidth = width;
		int viewHeight = availableHeight;
		if (m_fullscreen && m_remoteSize.cx > 0 && m_remoteSize.cy > 0 && viewWidth > 0 && viewHeight > 0)
		{
			if (static_cast<long long>(viewWidth) * m_remoteSize.cy > static_cast<long long>(viewHeight) * m_remoteSize.cx)
				viewWidth = std::max(1, MulDiv(viewHeight, m_remoteSize.cx, m_remoteSize.cy));
			else
				viewHeight = std::max(1, MulDiv(viewWidth, m_remoteSize.cy, m_remoteSize.cx));
		}
		MoveWindow(m_control, (width - viewWidth) / 2, top + (availableHeight - viewHeight) / 2,
			viewWidth, viewHeight, TRUE);
	}
	if (m_fullscreenButton)
	{
		const int left = width - m_buttonWidth - m_infoInset;
		SetWindowPos(m_fullscreenButton, HWND_TOP, std::max(0, left), 2, m_buttonWidth, m_infoHeight - 4, SWP_NOACTIVATE);
	}
	if (m_fullscreen && m_fullscreenBanner)
		layoutFullscreenBanner(width);
	InvalidateRect(m_frame, nullptr, TRUE);
}

void RDScreenViewer::close()
{
	if (m_events && m_cookie)
		m_events->Unadvise(m_cookie);
	m_cookie = 0;
	m_events.Release();
	if (m_viewer)
		m_viewer->Disconnect();
	m_viewer.Release();
	if (m_fullscreenBanner)
		DestroyWindow(m_fullscreenBanner);
	if (m_frame)
		DestroyWindow(m_frame);
	m_frame = nullptr;
	m_info = nullptr;
	m_fullscreenButton = nullptr;
	m_fullscreenBanner = nullptr;
	m_fullscreenStatus = nullptr;
	m_exitFullscreenButton = nullptr;
	m_control = nullptr;
	m_remoteSize = {};
}

LRESULT CALLBACK RDScreenViewer::WindowProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
	if (message == WM_NCCREATE)
	{
		const auto *creation = reinterpret_cast<const CREATESTRUCTW *>(lParam);
		SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(creation->lpCreateParams));
	}
	auto *viewer = reinterpret_cast<RDScreenViewer *>(GetWindowLongPtrW(window, GWLP_USERDATA));
	if (viewer && (message == WM_ACTIVATE || message == WM_DESTROY))
	{
		if (message == WM_ACTIVATE && LOWORD(wParam) != WA_INACTIVE)
		{
			if (!viewer->m_fullscreenHotkey)
				viewer->m_fullscreenHotkey = RegisterHotKey(window, FULLSCREEN_HOTKEY, MOD_NOREPEAT, VK_F11) != FALSE;
		}
		else if (viewer->m_fullscreenHotkey)
		{
			UnregisterHotKey(window, FULLSCREEN_HOTKEY);
			viewer->m_fullscreenHotkey = false;
		}
	}
	if (viewer && ((message == WM_HOTKEY && wParam == FULLSCREEN_HOTKEY && GetForegroundWindow() == window)
		|| (message == WM_COMMAND && HIWORD(wParam) == BN_CLICKED
			&& ((LOWORD(wParam) == FULLSCREEN_BUTTON && reinterpret_cast<HWND>(lParam) == viewer->m_fullscreenButton)
				|| (LOWORD(wParam) == EXIT_FULLSCREEN_BUTTON
					&& reinterpret_cast<HWND>(lParam) == viewer->m_exitFullscreenButton)))))
	{
		viewer->toggleFullscreen();
		return 0;
	}
	if (viewer && message == WM_TIMER && wParam == FULLSCREEN_TIMER && viewer->m_fullscreen)
	{
		viewer->updateFullscreenBanner();
		return 0;
	}
	if (viewer && message == WM_CLOSE)
	{
		PostMessageW(viewer->m_parent, SCREEN_EVENT, SCREEN_CLOSED, 0);
		return 0;
	}
	if (viewer && message == WM_SIZE && viewer->m_frame)
		viewer->layout();
	if (viewer && message == REMOTE_SIZE_CHANGED)
	{
		const SIZE size{static_cast<LONG>(wParam), static_cast<LONG>(lParam)};
		if (size.cx > 0 && size.cy > 0 && (size.cx != viewer->m_remoteSize.cx || size.cy != viewer->m_remoteSize.cy))
		{
			viewer->m_remoteSize = size;
			if (viewer->m_fullscreen)
				viewer->layout();
		}
		return 0;
	}
	if (viewer && viewer->m_fullscreen && message == WM_ERASEBKGND)
	{
		RECT area{};
		GetClientRect(window, &area);
		FillRect(reinterpret_cast<HDC>(wParam), &area, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
		return 1;
	}
	if (viewer && message == WM_CTLCOLORSTATIC && reinterpret_cast<HWND>(lParam) == viewer->m_info)
	{
		const auto device = reinterpret_cast<HDC>(wParam);
		SetBkColor(device, GetSysColor(COLOR_3DFACE));
		SetTextColor(device, GetSysColor(COLOR_BTNTEXT));
		return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_3DFACE));
	}
	return DefWindowProcW(window, message, wParam, lParam);
}

std::wstring RedirectInvitation(const std::wstring &invitation, unsigned short port)
{
	const std::wregex listener(LR"(<L\b[^>]*/>)");
	const std::wsregex_iterator first(invitation.begin(), invitation.end(), listener);
	if (first == std::wsregex_iterator{})
		return {};
	const auto start = static_cast<size_t>(first->position());
	const auto rest = start + first->length();
	return invitation.substr(0, start) + L"<L P=\"" + std::to_wstring(port) + L"\" N=\"127.0.0.1\"/>"
		+ std::regex_replace(invitation.substr(rest), listener, L"");
}

} // namespace rd
