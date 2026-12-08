// File: screen.h
// Author: Codex, 2026-11-18
// Purpose: Windows Desktop Sharing and ActiveX viewer ownership.
// Copyright: Remote Desk project contributors.

#ifndef __REMOTEDESK_SCREEN_H__
#define __REMOTEDESK_SCREEN_H__

#include <atlbase.h>
#include <rdpencomapi.h>

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace rd
{

constexpr UINT SCREEN_EVENT = WM_APP + 3;
constexpr WPARAM SCREEN_CLOSED = 0;
constexpr UINT SESSION_TOOLS = WM_APP + 8;
constexpr UINT SESSION_FILE_ACTION = WM_APP + 10;
constexpr size_t SESSION_MESSAGE_LIMIT = CONST_MAX_CHANNEL_MESSAGE_SIZE / sizeof(wchar_t) - 1;
using RDSessionMessage = std::function<void(std::wstring_view)>;
using RDCanDropFile = std::function<bool()>;
using RDDropFile = std::function<bool(const std::wstring &)>;

class RDScreenHost
{
public:
	RDScreenHost() = default;
	~RDScreenHost();
	HRESULT start(HWND parent, std::wstring &invitation, std::wstring &listenAddress, unsigned short &port);
	void stop();
	void setSessionReceiver(RDSessionMessage receiver);
	bool sendSessionMessage(std::wstring_view message) const;
	bool getSharedRect(RECT &rect) const;

private:
	RDScreenHost(const RDScreenHost &) = delete;
	RDScreenHost &operator=(const RDScreenHost &) = delete;
	void onEvent(DISPID eventId, const DISPPARAMS &parameters);
	void grantControl();

	ATL::CComPtr<IRDPSRAPISharingSession> m_session;
	ATL::CComPtr<IConnectionPoint> m_events;
	DWORD m_cookie = 0;
	bool m_started = false;
	HWND m_parent = nullptr;
	std::vector<ATL::CComPtr<IRDPSRAPIAttendee>> m_attendees;
	ATL::CComPtr<IRDPSRAPIVirtualChannel> m_channel;
	RDSessionMessage m_receiveSession;
	long m_channelAttendee = CONST_ATTENDEE_ID_DEFAULT;
};

class RDScreenViewer
{
public:
	RDScreenViewer() = default;
	~RDScreenViewer();
	HRESULT open(HWND parent, HINSTANCE instance, const std::wstring &title, const std::wstring &invitation,
		const std::wstring &connectionInfo, bool visible);
	void setConnectionInfo(const std::wstring &connectionInfo);
	void setFullscreenStatus(const std::wstring &protocol, std::function<unsigned long()> readLatency);
	bool handleShortcut(const MSG &message);
	void setSessionReceiver(RDSessionMessage receiver);
	bool sendSessionMessage(std::wstring_view message) const;
	void showSessionTools(bool visible);
	bool registerFileDrop(RDCanDropFile canDrop, RDDropFile onDrop);
	void setFileTransferActive(bool active);
	HWND window() const;
	void close();

private:
	RDScreenViewer(const RDScreenViewer &) = delete;
	RDScreenViewer &operator=(const RDScreenViewer &) = delete;
	static LRESULT CALLBACK WindowProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
	static LRESULT CALLBACK BannerProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
	static LRESULT CALLBACK CursorHook(int code, WPARAM wParam, LPARAM lParam);
	static LRESULT CALLBACK CursorProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam,
		UINT_PTR id, DWORD_PTR data);
	static BOOL CALLBACK InstallCursorHandler(HWND window, LPARAM data);
	static RDScreenViewer *viewerForCursor(HWND window);
	static bool handleCursor(HWND window, bool onlyCached);
	bool createFullscreenBanner(HINSTANCE instance);
	void layout();
	void toggleFullscreen();
	int fullscreenBannerWidth(int clientWidth) const;
	void layoutFullscreenBanner(int clientWidth);
	void updateFullscreenBanner();
	void updateCursor(double scale);
	bool applyScaledCursor(HWND window, bool onlyCached);
	void releaseScaledCursor();

	HWND m_frame = nullptr;
	HWND m_info = nullptr;
	HWND m_fullscreenButton = nullptr;
	HWND m_sessionTools = nullptr;
	HWND m_fullscreenBanner = nullptr;
	HWND m_fullscreenStatus = nullptr;
	HWND m_exitFullscreenButton = nullptr;
	HWND m_fullscreenFileButton = nullptr;
	HWND m_control = nullptr;
	HWND m_parent = nullptr;
	int m_infoHeight = 30;
	int m_infoInset = 10;
	int m_buttonWidth = 100;
	int m_edgeHeight = 5;
	int m_bannerWidth = 340;
	int m_bannerHeight = 42;
	int m_bannerProgress = 0;
	ULONGLONG m_bannerTick = 0;
	ULONGLONG m_nextLatencyRead = 0;
	std::wstring m_protocol;
	std::function<unsigned long()> m_readLatency;
	SIZE m_remoteSize{};
	double m_cursorScale = 1.0;
	double m_appliedCursorScale = 1.0;
	HWND m_cursorWindow = nullptr;
	HCURSOR m_sourceCursor = nullptr;
	HCURSOR m_scaledCursor = nullptr;
	std::vector<std::pair<DWORD, HHOOK>> m_cursorHooks;
	WINDOWPLACEMENT m_windowPlacement{sizeof(WINDOWPLACEMENT)};
	LONG_PTR m_windowStyle = 0;
	bool m_wasTopmost = false;
	bool m_fullscreen = false;
	bool m_fullscreenHotkey = false;
	bool m_sessionToolsAvailable = false;
	bool m_fileTransferActive = false;
	bool m_fileDropRegistered = false;
	ATL::CComPtr<IRDPSRAPIViewer> m_viewer;
	ATL::CComPtr<IRDPSRAPIVirtualChannel> m_channel;
	RDSessionMessage m_receiveSession;
	ATL::CComPtr<IConnectionPoint> m_events;
	DWORD m_cookie = 0;
};

std::wstring RedirectInvitation(const std::wstring &invitation, unsigned short port);

} // namespace rd

#endif // __REMOTEDESK_SCREEN_H__
