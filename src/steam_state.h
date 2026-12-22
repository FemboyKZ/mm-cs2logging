#ifndef _INCLUDE_CS2LOGGING_STEAM_STATE_H_
#define _INCLUDE_CS2LOGGING_STEAM_STATE_H_

#include <steam/steam_gameserver.h>

#include <functional>
#include <string>

// The engine logs Steam logons and losses without the result or whether Steam retries.
class SteamState
{
public:
	// onSummary gets the state as one line on every change.
	void Start(std::function<void(const std::string &)> onSummary);
	void Stop();

private:
	STEAM_GAMESERVER_CALLBACK_MANUAL(SteamState, OnConnected, SteamServersConnected_t, m_cbConnected);
	STEAM_GAMESERVER_CALLBACK_MANUAL(SteamState, OnDisconnected, SteamServersDisconnected_t, m_cbDisconnected);
	STEAM_GAMESERVER_CALLBACK_MANUAL(SteamState, OnConnectFailure, SteamServerConnectFailure_t, m_cbConnectFailure);
	STEAM_GAMESERVER_CALLBACK_MANUAL(SteamState, OnPolicy, GSPolicyResponse_t, m_cbPolicy);

	void LoggedOff(const char *what, EResult result, bool steamRetrying);
	void Publish();

	std::function<void(const std::string &)> m_onSummary;
	bool m_registered = false;
	double m_loggedOffSince = 0.0; // 0 while logged on
	bool m_wasLoggedOn = false;
	EResult m_lastResult = k_EResultOK;
	bool m_lastRetrying = false;
	int m_secure = -1; // -1 until Steam says
};

#endif // _INCLUDE_CS2LOGGING_STEAM_STATE_H_
