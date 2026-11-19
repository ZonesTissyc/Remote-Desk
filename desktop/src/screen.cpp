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

namespace rd
{
namespace
{

constexpr wchar_t VIEWER_CLASS[] = L"RemoteDesk.Viewer";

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
	const std::wstring &invitation)
{
	m_parent = parent;
	if (!ATL::AtlAxWinInit())
		return E_FAIL;
	WNDCLASSW style{};
	style.lpfnWndProc = WindowProcedure;
	style.hInstance = instance;
	style.hCursor = LoadCursorW(nullptr, IDC_ARROW);
	style.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
	style.lpszClassName = VIEWER_CLASS;
	if (!RegisterClassW(&style) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
		return HRESULT_FROM_WIN32(GetLastError());
	m_frame = CreateWindowExW(0, VIEWER_CLASS, title.c_str(), WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
		CW_USEDEFAULT, CW_USEDEFAULT, 1056, 728, parent, nullptr, instance, this);
	if (!m_frame)
		return HRESULT_FROM_WIN32(GetLastError());
	wchar_t classId[40]{};
	StringFromGUID2(__uuidof(RDPViewer), classId, ARRAYSIZE(classId));
	RECT area{};
	GetClientRect(m_frame, &area);
	m_control = CreateWindowExW(0, _T(ATLAXWIN_CLASS), classId, WS_CHILD | WS_VISIBLE | WS_TABSTOP,
		0, 0, area.right, area.bottom, m_frame, nullptr, instance, nullptr);
	HRESULT result = m_control ? S_OK : HRESULT_FROM_WIN32(GetLastError());
	ATL::CComPtr<IUnknown> control;
	if (SUCCEEDED(result))
		result = ATL::AtlAxGetControl(m_control, &control);
	if (SUCCEEDED(result))
		result = control->QueryInterface(IID_PPV_ARGS(&m_viewer));
	if (SUCCEEDED(result))
	{
		result = Subscribe(m_viewer, [this](DISPID id, const DISPPARAMS &) {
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

void RDScreenViewer::close()
{
	if (m_events && m_cookie)
		m_events->Unadvise(m_cookie);
	m_cookie = 0;
	m_events.Release();
	if (m_viewer)
		m_viewer->Disconnect();
	m_viewer.Release();
	if (m_frame)
		DestroyWindow(m_frame);
	m_frame = nullptr;
	m_control = nullptr;
}

LRESULT CALLBACK RDScreenViewer::WindowProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
	if (message == WM_NCCREATE)
	{
		const auto *creation = reinterpret_cast<const CREATESTRUCTW *>(lParam);
		SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(creation->lpCreateParams));
	}
	auto *viewer = reinterpret_cast<RDScreenViewer *>(GetWindowLongPtrW(window, GWLP_USERDATA));
	if (viewer && message == WM_CLOSE)
	{
		PostMessageW(viewer->m_parent, SCREEN_EVENT, SCREEN_CLOSED, 0);
		return 0;
	}
	if (viewer && message == WM_SIZE && viewer->m_control)
		MoveWindow(viewer->m_control, 0, 0, LOWORD(lParam), HIWORD(lParam), TRUE);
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
