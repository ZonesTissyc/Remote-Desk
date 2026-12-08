// File: screen.cpp
// Author: Codex, 2026-11-18
// Purpose: Windows Desktop Sharing and ActiveX viewer ownership.
// Copyright: Remote Desk project contributors.

#include "screen.h"

#include <atlhost.h>
#include <commctrl.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <functional>
#include <mutex>
#include <regex>

#include "ui/resources.h"

namespace rd
{
namespace
{

constexpr wchar_t VIEWER_CLASS[] = L"RemoteDesk.Viewer";
constexpr wchar_t FULLSCREEN_BANNER_CLASS[] = L"RemoteDesk.FullscreenBanner";
constexpr int FULLSCREEN_BUTTON = 301;
constexpr int EXIT_FULLSCREEN_BUTTON = 302;
constexpr int SESSION_TOOLS_BUTTON = 303;
constexpr int FULLSCREEN_FILE_BUTTON = 304;
constexpr int FULLSCREEN_HOTKEY = 1;
constexpr UINT_PTR FULLSCREEN_TIMER = 1;
constexpr UINT_PTR CURSOR_SUBCLASS = 1;
constexpr wchar_t CURSOR_VIEWER_PROPERTY[] = L"RemoteDesk.CursorViewer";
constexpr double MIN_CURSOR_SCALE = 0.375;
constexpr UINT REMOTE_SIZE_CHANGED = WM_APP + 1;
constexpr int BANNER_ANIMATION_MS = 160;
constexpr wchar_t SESSION_CHANNEL[] = L"RDTools";

// The RDP input window can run on a different thread from its ActiveX container.
std::mutex gs_cursorLock;

class RDFileDropTarget final : public IDropTarget
{
public:
	RDFileDropTarget(HWND window, RDCanDropFile canDrop, RDDropFile onDrop)
		: m_window(window), m_canDrop(std::move(canDrop)), m_onDrop(std::move(onDrop))
	{
	}

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **result) override
	{
		if (!result)
			return E_POINTER;
		*result = nullptr;
		if (iid != IID_IUnknown && iid != IID_IDropTarget)
			return E_NOINTERFACE;
		*result = static_cast<IDropTarget *>(this);
		AddRef();
		return S_OK;
	}

	ULONG STDMETHODCALLTYPE AddRef() override { return ++m_references; }

	ULONG STDMETHODCALLTYPE Release() override
	{
		const auto references = --m_references;
		if (!references)
			delete this;
		return references;
	}

	HRESULT STDMETHODCALLTYPE DragEnter(IDataObject *data, DWORD, POINTL, DWORD *effect) override
	{
		m_path = (*effect & DROPEFFECT_COPY) && allowsDrop() ? filePath(data) : std::wstring{};
		return DragOver(0, {}, effect);
	}

	HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL, DWORD *effect) override
	{
		const bool allowed = !m_path.empty() && allowsDrop();
		*effect = allowed ? *effect & DROPEFFECT_COPY : DROPEFFECT_NONE;
		return S_OK;
	}

	HRESULT STDMETHODCALLTYPE DragLeave() override
	{
		m_path.clear();
		return S_OK;
	}

	HRESULT STDMETHODCALLTYPE Drop(IDataObject *, DWORD, POINTL, DWORD *effect) override
	{
		const auto path = std::move(m_path);
		m_path.clear();
		const bool copied = !path.empty() && (*effect & DROPEFFECT_COPY) && allowsDrop() && m_onDrop(path);
		*effect = copied ? DROPEFFECT_COPY : DROPEFFECT_NONE;
		return S_OK;
	}

private:
	~RDFileDropTarget() = default;

	bool allowsDrop() const
	{
		return IsWindowEnabled(m_window) && (GetWindowLongPtrW(m_window, GWL_STYLE) & WS_POPUP) == 0 && m_canDrop();
	}

	static std::wstring filePath(IDataObject *data)
	{
		FORMATETC format{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
		STGMEDIUM medium{};
		if (!data || FAILED(data->GetData(&format, &medium)))
			return {};
		std::wstring path;
		const auto drop = reinterpret_cast<HDROP>(medium.hGlobal);
		if (medium.tymed == TYMED_HGLOBAL && drop && DragQueryFileW(drop, 0xffffffff, nullptr, 0) == 1)
		{
			const auto length = DragQueryFileW(drop, 0, nullptr, 0);
			path.resize(static_cast<size_t>(length) + 1);
			path.resize(DragQueryFileW(drop, 0, path.data(), length + 1));
		}
		ReleaseStgMedium(&medium);
		const auto attributes = path.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(path.c_str());
		return attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) ? std::wstring{} : path;
	}

	ULONG m_references = 1;
	HWND m_window;
	RDCanDropFile m_canDrop;
	RDDropFile m_onDrop;
	std::wstring m_path;
};

template<class T>
void CreateSessionChannel(T *session, ATL::CComPtr<IRDPSRAPIVirtualChannel> &channel)
{
	ATL::CComPtr<IRDPSRAPIVirtualChannelManager> channels;
	if (SUCCEEDED(session->get_VirtualChannelManager(&channels)) && channels)
		channels->CreateVirtualChannel(ATL::CComBSTR(SESSION_CHANNEL), CHANNEL_PRIORITY_MED, CHANNEL_FLAGS_LEGACY, &channel);
}

bool SendSessionData(IRDPSRAPIVirtualChannel *channel, long attendee, std::wstring_view message)
{
	if (!channel || message.empty() || message.size() > SESSION_MESSAGE_LIMIT)
		return false;
	const ATL::CComBSTR data(static_cast<int>(message.size()), message.data());
	return SUCCEEDED(channel->SendData(data, attendee, CHANNEL_FLAGS_LEGACY));
}

void ReadSessionData(const DISPPARAMS &args, long attendee, const RDSessionMessage &receive)
{
	if (!receive || args.cArgs != 3 || args.rgvarg[0].vt != VT_BSTR || args.rgvarg[1].vt != VT_I4
		|| args.rgvarg[1].lVal != attendee)
		return;
	const auto &object = args.rgvarg[2];
	IUnknown *source = object.vt == VT_DISPATCH ? object.pdispVal : object.vt == VT_UNKNOWN ? object.punkVal : nullptr;
	ATL::CComPtr<IRDPSRAPIVirtualChannel> channel;
	ATL::CComBSTR name;
	if (!source || FAILED(source->QueryInterface(IID_PPV_ARGS(&channel))) || FAILED(channel->get_Name(&name))
		|| !name || std::wstring_view(name, name.Length()) != SESSION_CHANNEL)
		return;
	const auto data = args.rgvarg[0].bstrVal;
	const auto length = SysStringLen(data);
	if (length > 0 && length <= SESSION_MESSAGE_LIMIT)
		receive(std::wstring_view(data, length));
}

// The Remote Desktop ActiveX type library exposes this interface outside rdpencomapi.h.
MIDL_INTERFACE("302D8188-0052-4807-806A-362B628F9AC5")
IMsRdpExtendedSettings : public IUnknown
{
	virtual HRESULT STDMETHODCALLTYPE put_Property(BSTR name, VARIANT *value) = 0;
	virtual HRESULT STDMETHODCALLTYPE get_Property(BSTR name, VARIANT *value) = 0;
};

BOOL CALLBACK EnableViewerUpscaling(HWND window, LPARAM)
{
	wchar_t className[32]{};
	GetClassNameW(window, className, ARRAYSIZE(className));
	if (lstrcmpW(className, L"AtlAxWin80") != 0)
		return TRUE;

	// Windows Desktop Sharing hosts the Remote Desktop client in a nested ATL window.
	ATL::CComPtr<IUnknown> control;
	ATL::CComPtr<IMsRdpExtendedSettings> settings;
	if (FAILED(ATL::AtlAxGetControl(window, &control)) || !control
		|| FAILED(control->QueryInterface(IID_PPV_ARGS(&settings))))
		return TRUE;

	ATL::CComVariant enabled(true);
	return FAILED(settings->put_Property(ATL::CComBSTR(L"EnableZoom"), &enabled));
}

SIZE CursorDimensions(HCURSOR cursor)
{
	ICONINFO info{};
	if (!GetIconInfo(cursor, &info))
		return {};
	BITMAP bitmap{};
	GetObjectW(info.hbmColor ? info.hbmColor : info.hbmMask, sizeof(bitmap), &bitmap);
	if (info.hbmColor)
		DeleteObject(info.hbmColor);
	if (info.hbmMask)
		DeleteObject(info.hbmMask);
	return {bitmap.bmWidth, info.hbmColor ? bitmap.bmHeight : bitmap.bmHeight / 2};
}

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
		CreateSessionChannel(m_session.p, m_channel);
		result = m_session->Open();
		m_started = SUCCEEDED(result);
		if (m_started && !m_channel)
			CreateSessionChannel(m_session.p, m_channel);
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
	m_channelAttendee = CONST_ATTENDEE_ID_DEFAULT;
	m_channel.Release();
	if (m_started)
		m_session->Close();
	m_started = false;
	m_session.Release();
}

void RDScreenHost::onEvent(DISPID eventId, const DISPPARAMS &parameters)
{
	if (eventId == DISPID_RDPSRAPI_EVENT_ON_VIRTUAL_CHANNEL_DATARECEIVED)
	{
		if (m_channelAttendee != CONST_ATTENDEE_ID_DEFAULT)
			ReadSessionData(parameters, m_channelAttendee, m_receiveSession);
		return;
	}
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
	const auto previous = m_channelAttendee;
	m_channelAttendee = CONST_ATTENDEE_ID_DEFAULT;
	for (size_t index = 0; index < m_attendees.size(); ++index)
	{
		const auto &attendee = m_attendees[index];
		const auto result = attendee->put_ControlLevel(index == 0 ? CTRL_LEVEL_INTERACTIVE : CTRL_LEVEL_VIEW);
		long id = 0;
		if (!m_channel || FAILED(attendee->get_Id(&id)))
			continue;
		const bool controller = index == 0 && SUCCEEDED(result);
		if (SUCCEEDED(m_channel->SetAccess(id, controller ? CHANNEL_ACCESS_ENUM_SENDRECEIVE : CHANNEL_ACCESS_ENUM_NONE))
			&& controller)
			m_channelAttendee = id;
	}
	if (m_channelAttendee != previous && m_receiveSession)
	{
		m_receiveSession({});
		if (m_channelAttendee != CONST_ATTENDEE_ID_DEFAULT)
			sendSessionMessage(L"AVAILABLE");
	}
	PostMessageW(m_parent, SCREEN_EVENT, DISPID_RDPSRAPI_EVENT_ON_ATTENDEE_CONNECTED,
		static_cast<LPARAM>(m_attendees.size()));
}

void RDScreenHost::setSessionReceiver(RDSessionMessage receiver)
{
	m_receiveSession = std::move(receiver);
}

bool RDScreenHost::sendSessionMessage(std::wstring_view message) const
{
	return m_channelAttendee != CONST_ATTENDEE_ID_DEFAULT && SendSessionData(m_channel, m_channelAttendee, message);
}

bool RDScreenHost::getSharedRect(RECT &rect) const
{
	return m_session && SUCCEEDED(m_session->GetDesktopSharedRect(&rect.left, &rect.top, &rect.right, &rect.bottom))
		&& rect.right > rect.left && rect.bottom > rect.top;
}

RDScreenViewer::~RDScreenViewer()
{
	close();
}

HRESULT RDScreenViewer::open(HWND parent, HINSTANCE instance, const std::wstring &title,
	const std::wstring &invitation, const std::wstring &connectionInfo, bool visible)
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
		m_sessionTools = CreateWindowExW(0, L"BUTTON", nullptr, WS_CHILD | WS_TABSTOP,
			0, 0, 0, 0, m_frame, reinterpret_cast<HMENU>(static_cast<INT_PTR>(SESSION_TOOLS_BUTTON)), instance, nullptr);
		if (m_sessionTools)
		{
			SetButtonLabel(m_sessionTools, instance, RID_SESSION_TOOLS);
			SendMessageW(m_sessionTools, WM_SETFONT, reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), FALSE);
		}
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
			if (id == DISPID_RDPSRAPI_EVENT_ON_VIRTUAL_CHANNEL_DATARECEIVED)
			{
				ReadSessionData(parameters, CONST_ATTENDEE_ID_HOST, m_receiveSession);
				return;
			}
			if (id == DISPID_RDPSRAPI_EVENT_ON_VIEWER_CONNECTED)
				sendSessionMessage(L"HELLO");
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
		EnumChildWindows(m_control, EnableViewerUpscaling, 0);
		CreateSessionChannel(m_viewer.p, m_channel);
		m_viewer->put_SmartSizing(VARIANT_TRUE);
		result = m_viewer->Connect(ATL::CComBSTR(invitation.c_str()), ATL::CComBSTR(L"RemoteDesk"), ATL::CComBSTR(L""));
		if (SUCCEEDED(result) && !m_channel)
			CreateSessionChannel(m_viewer.p, m_channel);
	}
	if (FAILED(result))
	{
		close();
		return result;
	}
	updateCursor(m_cursorScale);
	if (visible)
	{
		ShowWindow(m_frame, SW_SHOW);
		SetFocus(m_control);
	}
	return S_OK;
}

void RDScreenViewer::setConnectionInfo(const std::wstring &connectionInfo)
{
	SetWindowTextW(m_info, connectionInfo.c_str());
}

void RDScreenViewer::setSessionReceiver(RDSessionMessage receiver)
{
	m_receiveSession = std::move(receiver);
}

bool RDScreenViewer::sendSessionMessage(std::wstring_view message) const
{
	return SendSessionData(m_channel, CONST_ATTENDEE_ID_HOST, message);
}

bool RDScreenViewer::registerFileDrop(RDCanDropFile canDrop, RDDropFile onDrop)
{
	ATL::CComPtr<IDropTarget> target;
	target.Attach(new RDFileDropTarget(m_frame, std::move(canDrop), std::move(onDrop)));
	m_fileDropRegistered = SUCCEEDED(RegisterDragDrop(m_frame, target));
	return m_fileDropRegistered;
}

void RDScreenViewer::showSessionTools(bool visible)
{
	m_sessionToolsAvailable = visible;
	if (m_sessionTools)
		ShowWindow(m_sessionTools, visible && !m_fullscreen ? SW_SHOWNA : SW_HIDE);
	if (m_fullscreenFileButton)
		ShowWindow(m_fullscreenFileButton, visible ? SW_SHOWNA : SW_HIDE);
	if (m_frame)
		layout();
}

void RDScreenViewer::setFileTransferActive(bool active)
{
	if (m_fileTransferActive == active)
		return;
	m_fileTransferActive = active;
	if (m_fullscreenFileButton)
	{
		const auto instance = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(m_frame, GWLP_HINSTANCE));
		SetButtonLabel(m_fullscreenFileButton, instance, active ? RID_FILE_PAUSE : RID_FILE_SEND);
	}
}

HWND RDScreenViewer::window() const
{
	return m_frame;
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
	m_fullscreenFileButton = CreateWindowExW(0, L"BUTTON", nullptr, WS_CHILD | WS_TABSTOP,
		0, 0, 0, 0, m_fullscreenBanner, reinterpret_cast<HMENU>(static_cast<INT_PTR>(FULLSCREEN_FILE_BUTTON)),
		instance, nullptr);
	if (!m_fullscreenStatus || !m_exitFullscreenButton || !m_fullscreenFileButton)
		return false;
	const auto font = reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT));
	SendMessageW(m_fullscreenStatus, WM_SETFONT, font, FALSE);
	SendMessageW(m_exitFullscreenButton, WM_SETFONT, font, FALSE);
	SendMessageW(m_fullscreenFileButton, WM_SETFONT, font, FALSE);
	SetButtonLabel(m_exitFullscreenButton, instance, RID_VIEWER_EXIT_FULLSCREEN);
	SetButtonLabel(m_fullscreenFileButton, instance, RID_FILE_SEND);
	return true;
}

LRESULT CALLBACK RDScreenViewer::BannerProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
	if (message == WM_COMMAND && HIWORD(wParam) == BN_CLICKED
		&& (LOWORD(wParam) == EXIT_FULLSCREEN_BUTTON || LOWORD(wParam) == FULLSCREEN_FILE_BUTTON))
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
		if (m_sessionTools && m_sessionToolsAvailable)
			ShowWindow(m_sessionTools, SW_SHOWNA);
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
		if (m_sessionTools)
			ShowWindow(m_sessionTools, SW_HIDE);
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

int RDScreenViewer::fullscreenBannerWidth(int clientWidth) const
{
	return std::min(clientWidth, m_bannerWidth + (m_sessionToolsAvailable ? m_buttonWidth + m_infoInset : 0));
}

void RDScreenViewer::layoutFullscreenBanner(int clientWidth)
{
	const int width = fullscreenBannerWidth(clientWidth);
	const int buttonCount = m_sessionToolsAvailable ? 2 : 1;
	const int buttonWidth = std::min(m_buttonWidth, std::max(0, width / (buttonCount + 1) - m_infoInset));
	const int exitLeft = std::max(0, width - buttonWidth - m_infoInset);
	const int fileLeft = std::max(0, exitLeft - buttonWidth - m_infoInset);
	const int buttonsLeft = m_sessionToolsAvailable ? fileLeft : exitLeft;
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
	MoveWindow(m_fullscreenStatus, m_infoInset, 0, std::max(0, buttonsLeft - 2 * m_infoInset), m_bannerHeight, TRUE);
	MoveWindow(m_exitFullscreenButton, exitLeft, buttonInset, buttonWidth, m_infoHeight, TRUE);
	MoveWindow(m_fullscreenFileButton, fileLeft, buttonInset, buttonWidth, m_infoHeight, TRUE);
}

void RDScreenViewer::updateFullscreenBanner()
{
	RECT area{};
	GetClientRect(m_frame, &area);
	const int width = fullscreenBannerWidth(area.right);
	const int left = (area.right - width) / 2;
	const HWND foreground = GetForegroundWindow();
	const bool viewerActive = foreground == m_frame || foreground == m_fullscreenBanner;
	// The native button can activate its popup and capture the mouse until the click completes.
	const auto capture = GetCapture();
	const bool pressingButton = capture == m_exitFullscreenButton || capture == m_fullscreenFileButton;
	POINT cursor{};
	const bool cursorInBanner = GetCursorPos(&cursor) && ScreenToClient(m_frame, &cursor)
		&& cursor.x >= left && cursor.x < left + width && cursor.y >= 0
		&& cursor.y < (m_bannerProgress > 0 ? m_bannerHeight : m_edgeHeight);
	const bool reveal = pressingButton || (viewerActive && cursorInBanner);
	const auto now = GetTickCount64();
	const int elapsed = static_cast<int>(std::min<ULONGLONG>(now - m_bannerTick, BANNER_ANIMATION_MS));
	m_bannerTick = now;
	const int progress = viewerActive || pressingButton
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
	const int buttons = m_sessionTools && IsWindowVisible(m_sessionTools) ? 2 : 1;
	if (m_info)
		MoveWindow(m_info, m_infoInset, 0, std::max(0, width - (buttons + 2) * m_infoInset - buttons * m_buttonWidth),
			m_infoHeight, TRUE);
	if (m_control)
	{
		const int top = m_fullscreen ? 0 : m_infoHeight;
		const int availableHeight = std::max(0, height - top);
		int viewWidth = width;
		int viewHeight = availableHeight;
		if (m_remoteSize.cx > 0 && m_remoteSize.cy > 0 && viewWidth > 0 && viewHeight > 0)
		{
			if (static_cast<long long>(viewWidth) * m_remoteSize.cy > static_cast<long long>(viewHeight) * m_remoteSize.cx)
				viewWidth = std::max(1, MulDiv(viewHeight, m_remoteSize.cx, m_remoteSize.cy));
			else
				viewHeight = std::max(1, MulDiv(viewWidth, m_remoteSize.cy, m_remoteSize.cx));
		}
		MoveWindow(m_control, (width - viewWidth) / 2, top + (availableHeight - viewHeight) / 2,
			viewWidth, viewHeight, TRUE);
		const double scale = !m_fullscreen && m_remoteSize.cx > 0 && m_remoteSize.cy > 0
			? std::min(static_cast<double>(viewWidth) / m_remoteSize.cx,
				static_cast<double>(viewHeight) / m_remoteSize.cy) : 1.0;
		updateCursor(scale);
	}
	if (m_fullscreenButton)
	{
		const int left = width - m_buttonWidth - m_infoInset;
		SetWindowPos(m_fullscreenButton, HWND_TOP, std::max(0, left), 2, m_buttonWidth, m_infoHeight - 4, SWP_NOACTIVATE);
		if (m_sessionTools)
			SetWindowPos(m_sessionTools, HWND_TOP, std::max(0, left - m_buttonWidth - m_infoInset), 2,
				m_buttonWidth, m_infoHeight - 4, SWP_NOACTIVATE);
	}
	if (m_fullscreen && m_fullscreenBanner)
		layoutFullscreenBanner(width);
	InvalidateRect(m_frame, nullptr, TRUE);
}

BOOL CALLBACK RDScreenViewer::InstallCursorHandler(HWND window, LPARAM data)
{
	auto *viewer = reinterpret_cast<RDScreenViewer *>(data);
	DWORD process = 0;
	const DWORD thread = GetWindowThreadProcessId(window, &process);
	if (!thread || process != GetCurrentProcessId())
		return TRUE;
	const auto existing = std::find_if(viewer->m_cursorHooks.begin(), viewer->m_cursorHooks.end(),
		[thread](const auto &entry) { return entry.first == thread; });
	if (existing == viewer->m_cursorHooks.end())
	{
		if (const auto hook = SetWindowsHookExW(WH_CALLWNDPROC, CursorHook, nullptr, thread))
			viewer->m_cursorHooks.emplace_back(thread, hook);
	}
	return TRUE;
}

LRESULT CALLBACK RDScreenViewer::CursorHook(int code, WPARAM wParam, LPARAM lParam)
{
	if (code == HC_ACTION)
	{
		const auto &message = *reinterpret_cast<const CWPSTRUCT *>(lParam);
		if (message.message == WM_SETCURSOR && reinterpret_cast<HWND>(message.wParam) == message.hwnd
			&& LOWORD(message.lParam) == HTCLIENT)
		{
			std::lock_guard<std::mutex> lock(gs_cursorLock);
			if (viewerForCursor(message.hwnd))
				SetWindowSubclass(message.hwnd, CursorProcedure, CURSOR_SUBCLASS, 0);
		}
	}
	return CallNextHookEx(nullptr, code, wParam, lParam);
}

LRESULT CALLBACK RDScreenViewer::CursorProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam,
	UINT_PTR id, DWORD_PTR)
{
	if (message == WM_NCDESTROY)
		RemoveWindowSubclass(window, CursorProcedure, id);
	const bool clientCursor = message == WM_SETCURSOR && reinterpret_cast<HWND>(wParam) == window
		&& LOWORD(lParam) == HTCLIENT;
	// Keep the scaled cursor selected when the control would only reinstall the same native shape.
	if (clientCursor && handleCursor(window, true))
		return TRUE;
	const auto result = DefSubclassProc(window, message, wParam, lParam);
	if (clientCursor)
		return handleCursor(window, false) ? TRUE : result;
	POINT point{};
	if (message == WM_MOUSEMOVE && GetCursorPos(&point) && WindowFromPoint(point) == window)
		handleCursor(window, false);
	if (message == WM_MOUSELEAVE || message == WM_NCDESTROY)
	{
		std::lock_guard<std::mutex> lock(gs_cursorLock);
		if (auto *viewer = viewerForCursor(window); viewer && viewer->m_cursorWindow == window)
			viewer->m_cursorWindow = nullptr;
	}
	return result;
}

RDScreenViewer *RDScreenViewer::viewerForCursor(HWND window)
{
	const auto frame = GetAncestor(window, GA_ROOT);
	auto *viewer = static_cast<RDScreenViewer *>(GetPropW(frame, CURSOR_VIEWER_PROPERTY));
	return viewer && (window == viewer->m_control || IsChild(viewer->m_control, window)) ? viewer : nullptr;
}

bool RDScreenViewer::handleCursor(HWND window, bool onlyCached)
{
	std::lock_guard<std::mutex> lock(gs_cursorLock);
	auto *viewer = viewerForCursor(window);
	return viewer && viewer->applyScaledCursor(window, onlyCached);
}

void RDScreenViewer::updateCursor(double scale)
{
	{
		std::lock_guard<std::mutex> lock(gs_cursorLock);
		m_cursorScale = std::clamp(scale, MIN_CURSOR_SCALE, 1.0);
		SetPropW(m_frame, CURSOR_VIEWER_PROPERTY, this);
	}
	const auto context = reinterpret_cast<LPARAM>(this);
	InstallCursorHandler(m_control, context);
	EnumChildWindows(m_control, InstallCursorHandler, context);

	if (GetCapture())
		return;
	POINT cursor{};
	if (!GetCursorPos(&cursor))
		return;
	const auto target = WindowFromPoint(cursor);
	if (target == m_control || IsChild(m_control, target))
		SendNotifyMessageW(target, WM_SETCURSOR, reinterpret_cast<WPARAM>(target), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
}

bool RDScreenViewer::applyScaledCursor(HWND window, bool onlyCached)
{
	if (m_cursorScale == 1.0)
	{
		releaseScaledCursor();
		return false;
	}
	const auto current = GetCursor();
	if (onlyCached && (window != m_cursorWindow || !m_scaledCursor
		|| (current != m_scaledCursor && current != m_sourceCursor)))
		return false;
	const auto source = current == m_scaledCursor && current ? m_sourceCursor : current;
	if (!source)
		return false;
	if (source != m_sourceCursor || m_cursorScale != m_appliedCursorScale)
	{
		const auto size = CursorDimensions(source);
		if (size.cx <= 0 || size.cy <= 0)
			return false;
		const auto width = std::max(1, static_cast<int>(std::lround(size.cx * m_cursorScale)));
		const auto height = std::max(1, static_cast<int>(std::lround(size.cy * m_cursorScale)));
		const auto scaled = static_cast<HCURSOR>(CopyImage(source, IMAGE_CURSOR, width, height, 0));
		if (!scaled)
			return false;
		SetCursor(scaled);
		if (m_scaledCursor)
			DestroyCursor(m_scaledCursor);
		m_scaledCursor = scaled;
		m_sourceCursor = source;
		m_appliedCursorScale = m_cursorScale;
	}
	if (!m_scaledCursor)
		return false;
	if (GetCursor() != m_scaledCursor)
		SetCursor(m_scaledCursor);
	if (window != m_cursorWindow)
	{
		TRACKMOUSEEVENT leave{sizeof(leave), TME_LEAVE, window, 0};
		if (TrackMouseEvent(&leave))
			m_cursorWindow = window;
	}
	return true;
}

void RDScreenViewer::releaseScaledCursor()
{
	if (m_scaledCursor)
	{
		if (GetCursor() == m_scaledCursor)
			SetCursor(m_sourceCursor);
		DestroyCursor(m_scaledCursor);
	}
	m_sourceCursor = nullptr;
	m_scaledCursor = nullptr;
	m_cursorWindow = nullptr;
}

void RDScreenViewer::close()
{
	{
		std::lock_guard<std::mutex> lock(gs_cursorLock);
		if (m_frame)
			RemovePropW(m_frame, CURSOR_VIEWER_PROPERTY);
		m_cursorScale = 1.0;
	}
	for (const auto &entry : m_cursorHooks)
		UnhookWindowsHookEx(entry.second);
	m_cursorHooks.clear();
	if (m_fileDropRegistered)
	{
		RevokeDragDrop(m_frame);
		m_fileDropRegistered = false;
	}
	if (m_events && m_cookie)
		m_events->Unadvise(m_cookie);
	m_cookie = 0;
	m_events.Release();
	if (m_viewer)
		m_viewer->Disconnect();
	m_channel.Release();
	m_viewer.Release();
	if (m_fullscreenBanner)
		DestroyWindow(m_fullscreenBanner);
	if (m_frame)
		DestroyWindow(m_frame);
	releaseScaledCursor();
	m_frame = nullptr;
	m_info = nullptr;
	m_fullscreenButton = nullptr;
	m_sessionTools = nullptr;
	m_fullscreenBanner = nullptr;
	m_fullscreenStatus = nullptr;
	m_exitFullscreenButton = nullptr;
	m_fullscreenFileButton = nullptr;
	m_sessionToolsAvailable = false;
	m_fileTransferActive = false;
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
	if (viewer && message == WM_COMMAND && LOWORD(wParam) == SESSION_TOOLS_BUTTON && HIWORD(wParam) == BN_CLICKED
		&& reinterpret_cast<HWND>(lParam) == viewer->m_sessionTools && viewer->m_sessionToolsAvailable)
	{
		PostMessageW(viewer->m_parent, SESSION_TOOLS, 0, 0);
		return 0;
	}
	if (viewer && message == WM_COMMAND && LOWORD(wParam) == FULLSCREEN_FILE_BUTTON && HIWORD(wParam) == BN_CLICKED
		&& reinterpret_cast<HWND>(lParam) == viewer->m_fullscreenFileButton && viewer->m_fullscreen
		&& viewer->m_sessionToolsAvailable && IsWindowVisible(viewer->m_fullscreenFileButton))
	{
		PostMessageW(viewer->m_parent, SESSION_FILE_ACTION, 0, reinterpret_cast<LPARAM>(window));
		return 0;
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
			viewer->layout();
		}
		return 0;
	}
	if (viewer && message == WM_ERASEBKGND)
	{
		RECT area{};
		GetClientRect(window, &area);
		if (!viewer->m_fullscreen)
		{
			const RECT toolbar{area.left, area.top, area.right,
				std::min(area.bottom, static_cast<LONG>(viewer->m_infoHeight))};
			FillRect(reinterpret_cast<HDC>(wParam), &toolbar, GetSysColorBrush(COLOR_3DFACE));
			area.top = toolbar.bottom;
		}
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
