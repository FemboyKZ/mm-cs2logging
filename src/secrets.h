#ifndef _INCLUDE_CS2LOGGING_SECRETS_H_
#define _INCLUDE_CS2LOGGING_SECRETS_H_

#include <string>

namespace secrets
{
	// A command, cvar or launch parameter whose value must not reach the log.
	bool IsSecretName(const char *name);
	// For protected cvars the patterns miss.
	void AddSecretName(const char *name);

	// Hides whatever follows a secret name in a command line.
	void RedactCommand(std::string &line);

	// Hides secret values in console text: launch parameters, cvar printouts and the engine's logon token line.
	void Redact(std::string &text);
	// The same for a signal handler: passes the result to sink in pieces, allocating nothing.
	void Redact(const char *text, size_t size, void (*sink)(void *context, const char *data, size_t size), void *context);
} // namespace secrets

#endif // _INCLUDE_CS2LOGGING_SECRETS_H_
