#ifndef _INCLUDE_CS2LOGGING_SECRETS_H_
#define _INCLUDE_CS2LOGGING_SECRETS_H_

#include <string>

namespace secrets
{
	// A command, cvar or launch parameter whose value must not reach the log.
	bool IsSecretName(const char *name);

	// Hides secret values in console text: launch parameters, cvar printouts and the engine's logon token line.
	void Redact(std::string &text);
} // namespace secrets

#endif // _INCLUDE_CS2LOGGING_SECRETS_H_
