#include "steam_state.h"

#include "utils/log.h"

#include <tier0/platform.h>

#include <cstdio>
#include <utility>

namespace
{
	const char *ResultName(EResult result)
	{
		switch (result)
		{
			case k_EResultOK:
				return "OK";
			case k_EResultFail:
				return "Fail";
			case k_EResultNoConnection:
				return "NoConnection";
			case k_EResultInvalidPassword:
				return "InvalidPassword";
			case k_EResultLoggedInElsewhere:
				return "LoggedInElsewhere";
			case k_EResultInvalidParam:
				return "InvalidParam";
			case k_EResultBusy:
				return "Busy";
			case k_EResultAccessDenied:
				return "AccessDenied";
			case k_EResultTimeout:
				return "Timeout";
			case k_EResultBanned:
				return "Banned";
			case k_EResultAccountNotFound:
				return "AccountNotFound";
			case k_EResultServiceUnavailable:
				return "ServiceUnavailable";
			case k_EResultRevoked:
				return "Revoked";
			case k_EResultExpired:
				return "Expired";
			case k_EResultLogonSessionReplaced:
				return "LogonSessionReplaced";
			case k_EResultConnectFailed:
				return "ConnectFailed";
			case k_EResultRemoteDisconnect:
				return "RemoteDisconnect";
			case k_EResultAccountDisabled:
				return "AccountDisabled";
			case k_EResultTryAnotherCM:
				return "TryAnotherCM";
			case k_EResultAlreadyLoggedInElsewhere:
				return "AlreadyLoggedInElsewhere";
			case k_EResultRateLimitExceeded:
				return "RateLimitExceeded";
			case k_EResultTimeNotSynced:
				return "TimeNotSynced";
			case k_EResultGSLTDenied:
				return "GSLTDenied";
			case k_EResultGSOwnerDenied:
				return "GSOwnerDenied";
			case k_EResultGSLTExpired:
				return "GSLTExpired";
			default:
				return "unnamed";
		}
	}

	// steamclient's CCMInterface stays logged off after these; SteamServersDisconnected_t doesn't say so.
	bool SteamRetriesAfter(EResult result)
	{
		switch (result)
		{
			case k_EResultInvalidPassword:
			case k_EResultLoggedInElsewhere:
			case k_EResultInvalidProtocolVer:
			case k_EResultInvalidParam:
			case k_EResultAccessDenied:
			case k_EResultAccountNotFound:
			case k_EResultRevoked:
			case k_EResultExpired:
			case k_EResultIPNotFound:
			case k_EResultLogonSessionReplaced:
			case k_EResultAccountDisabled:
			case k_EResultPasswordRequiredToKickSession:
			case k_EResultAlreadyLoggedInElsewhere:
			case k_EResultPasswordUnset:
			case k_EResultExternalAccountUnlinked:
			case k_EResultPSNTicketInvalid:
			case k_EResultExternalAccountAlreadyLinked:
			case k_EResultAccountLogonDenied:
			case k_EResultInvalidLoginAuthCode:
			case k_EResultAccountLogonDeniedNoMail:
			case k_EResultParentalControlRestricted:
			case k_EResultExpiredLoginAuthCode:
			case k_EResultIPLoginRestrictionFailed:
			case k_EResultRateLimitExceeded:
			case k_EResultAccountLoginDeniedNeedTwoFactor:
			case k_EResultItemDeleted:
			case k_EResultTwoFactorCodeMismatch:
			case k_EResultTimeNotSynced:
			case k_EResultGSLTDenied:
			case k_EResultGSOwnerDenied:
			case k_EResultGSLTExpired:
			case k_EResultMustAgreeToSSA:
			case k_EResultLauncherMigrated:
			case k_EResultInvalidSignature:
				return false;
			default:
				return true;
		}
	}

	const char *Hint(EResult result)
	{
		switch (result)
		{
			case k_EResultInvalidPassword:
			case k_EResultRevoked:
			case k_EResultExpired:
			case k_EResultGSLTDenied:
			case k_EResultGSOwnerDenied:
			case k_EResultGSLTExpired:
				return "The login token is no longer accepted, replace the +sv_setsteamaccount token.";
			case k_EResultLoggedInElsewhere:
			case k_EResultLogonSessionReplaced:
			case k_EResultAlreadyLoggedInElsewhere:
				return "Another server logged on with this login token, each server needs its own.";
			case k_EResultTimeNotSynced:
				return "The server clock is off, check its time sync.";
			default:
				return nullptr;
		}
	}

	std::string Identity(ISteamGameServer *server)
	{
		char text[96];
		const SteamIPAddress_t ip = server->GetPublicIP();
		if (ip.m_eType == k_ESteamIPTypeIPv4 && ip.m_unIPv4 != 0)
		{
			const uint32_t a = ip.m_unIPv4;
			std::snprintf(text, sizeof(text), "SteamID %llu, public IP %u.%u.%u.%u",
						  static_cast<unsigned long long>(server->GetSteamID().ConvertToUint64()), a >> 24, (a >> 16) & 0xff, (a >> 8) & 0xff,
						  a & 0xff);
		}
		else
		{
			std::snprintf(text, sizeof(text), "SteamID %llu, no public IPv4",
						  static_cast<unsigned long long>(server->GetSteamID().ConvertToUint64()));
		}
		return text;
	}
} // namespace

void SteamState::Start(std::function<void(const std::string &)> onSummary)
{
	m_onSummary = std::move(onSummary);
	// The plugin's instance outlives Unload.
	m_loggedOffSince = 0.0;
	m_wasLoggedOn = false;
	m_lastResult = k_EResultOK;
	m_lastRetrying = false;
	m_secure = -1;
	m_cbConnected.Register(this, &SteamState::OnConnected);
	m_cbDisconnected.Register(this, &SteamState::OnDisconnected);
	m_cbConnectFailure.Register(this, &SteamState::OnConnectFailure);
	m_cbPolicy.Register(this, &SteamState::OnPolicy);
	m_registered = true;

	// Late load: no event announces what happened before it.
	ISteamGameServer *server = SteamGameServer();
	if (server && server->BLoggedOn())
	{
		m_secure = server->BSecure() ? 1 : 0;
		m_wasLoggedOn = true;
	}
	else if (server)
	{
		m_loggedOffSince = Plat_FloatTime();
		// LAN servers never log on.
		MMU_LOG_INFO("Not logged on to Steam at load.\n");
	}
	Publish();
}

void SteamState::Stop()
{
	// Unregister calls into Steam even when nothing is registered.
	if (m_registered)
	{
		m_cbConnected.Unregister();
		m_cbDisconnected.Unregister();
		m_cbConnectFailure.Unregister();
		m_cbPolicy.Unregister();
		m_registered = false;
	}
}

void SteamState::OnConnected(SteamServersConnected_t *)
{
	ISteamGameServer *server = SteamGameServer();
	const std::string identity = server ? Identity(server) : "no game server interface";
	if (m_loggedOffSince > 0.0)
	{
		MMU_LOG_INFO("Logged on to Steam%s after %.0f s: %s.\n", m_wasLoggedOn ? " again" : "", Plat_FloatTime() - m_loggedOffSince,
					 identity.c_str());
	}
	else
	{
		MMU_LOG_INFO("Logged on to Steam: %s.\n", identity.c_str());
	}
	m_loggedOffSince = 0.0;
	m_wasLoggedOn = true;
	m_lastResult = k_EResultOK;
	Publish();
}

void SteamState::OnDisconnected(SteamServersDisconnected_t *pParam)
{
	LoggedOff("Lost the connection to Steam", pParam->m_eResult, SteamRetriesAfter(pParam->m_eResult));
}

void SteamState::OnConnectFailure(SteamServerConnectFailure_t *pParam)
{
	LoggedOff("Could not log on to Steam", pParam->m_eResult, pParam->m_bStillRetrying);
}

void SteamState::OnPolicy(GSPolicyResponse_t *pParam)
{
	const int secure = pParam->m_bSecure ? 1 : 0;
	if (secure == m_secure)
	{
		return;
	}
	m_secure = secure;
	MMU_LOG_INFO("VAC secure mode %s.\n", secure ? "on" : "off");
	Publish();
}

void SteamState::LoggedOff(const char *what, EResult result, bool steamRetrying)
{
	const bool first = m_loggedOffSince == 0.0;
	if (first)
	{
		m_loggedOffSince = Plat_FloatTime();
		m_secure = -1;
	}
	// Steam reports every failed attempt of its own retry loop.
	else if (result == m_lastResult && steamRetrying == m_lastRetrying)
	{
		return;
	}
	m_lastResult = result;
	m_lastRetrying = steamRetrying;

	MMU_LOG_WARN("%s: %s (%d), Steam %s.\n", what, ResultName(result), static_cast<int>(result), steamRetrying ? "keeps retrying" : "does not retry");
	if (const char *hint = Hint(result))
	{
		MMU_LOG_WARN("%s\n", hint);
	}
	Publish();
}

void SteamState::Publish()
{
	ISteamGameServer *server = SteamGameServer();
	std::string summary = "Steam: ";
	if (!server)
	{
		summary += "game server not running";
	}
	else if (!server->BLoggedOn())
	{
		summary += "not logged on";
		if (m_lastResult != k_EResultOK)
		{
			char text[96];
			std::snprintf(text, sizeof(text), ", last result %s (%d), Steam %s", ResultName(m_lastResult), static_cast<int>(m_lastResult),
						  m_lastRetrying ? "keeps retrying" : "does not retry");
			summary += text;
		}
	}
	else
	{
		summary += "logged on, " + Identity(server);
		if (m_secure >= 0)
		{
			summary += m_secure ? ", VAC secure" : ", not VAC secure";
		}
	}
	m_onSummary(summary);
}
