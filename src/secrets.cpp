#include "secrets.h"

#include <algorithm>
#include <cctype>
#include <cstring>

namespace secrets
{
	namespace
	{
		bool ContainsNoCase(const char *text, const char *part)
		{
			const size_t length = std::strlen(part);
			for (; *text; text++)
			{
				size_t i = 0;
				while (i < length && text[i] && std::tolower(static_cast<unsigned char>(text[i])) == part[i])
				{
					i++;
				}
				if (i == length)
				{
					return true;
				}
			}
			return false;
		}

		bool IsSpace(char c)
		{
			return std::isspace(static_cast<unsigned char>(c)) != 0;
		}

		// The value after a secret -name or +name: the next word, or a quoted string, unless it is the next parameter.
		size_t HideParameterValue(std::string &text, size_t nameEnd)
		{
			size_t value = nameEnd;
			while (value < text.size() && (text[value] == ' ' || text[value] == '\t'))
			{
				value++;
			}
			if (value == nameEnd || value >= text.size() || text[value] == '\n' || text[value] == '\r' || text[value] == '-' || text[value] == '+')
			{
				return nameEnd;
			}
			size_t end = value + 1;
			if (text[value] == '"')
			{
				const size_t close = text.find('"', value + 1);
				if (close != std::string::npos && close < text.find('\n', value + 1))
				{
					end = close + 1;
				}
			}
			while (end < text.size() && !IsSpace(text[end]))
			{
				end++;
			}
			text.replace(value, end - value, "<hidden>");
			return value + 8;
		}
	} // namespace

	bool IsSecretName(const char *name)
	{
		for (const char *part : {"password", "token", "authkey", "apikey", "secret"})
		{
			if (ContainsNoCase(name, part))
			{
				return true;
			}
		}
		// dathost_game_server_id is DatHost's own launch parameter, not a cvar.
		return std::strcmp(name, "sv_setsteamaccount") == 0 || std::strcmp(name, "dathost_game_server_id") == 0;
	}

	void Redact(std::string &text)
	{
		size_t pos = 0;
		while (pos < text.size())
		{
			while (pos < text.size() && IsSpace(text[pos]))
			{
				pos++;
			}
			const size_t start = pos;
			while (pos < text.size() && !IsSpace(text[pos]))
			{
				pos++;
			}
			if (pos - start >= 2 && (text[start] == '-' || text[start] == '+') && IsSecretName(text.substr(start + 1, pos - start - 1).c_str()))
			{
				pos = HideParameterValue(text, pos);
			}
			// tier0 prints a cvar asked for by name as "name = value ( def. ... )", protected or not.
			else if (pos > start && text.compare(pos, 3, " = ") == 0 && IsSecretName(text.substr(start, pos - start).c_str()))
			{
				const size_t value = pos + 3;
				const size_t newline = std::min(text.find('\n', value), text.size());
				const size_t paren = text.find(" (", value);
				const size_t end = paren < newline ? paren : newline;
				text.replace(value, end - value, "<hidden>");
				pos = value + 8;
			}
		}

		// The engine's own "Logging into Steam gameserver account with logon token 'ABCDEF12xxxx...'" keeps 8 characters.
		const std::string marker = "logon token '";
		for (size_t at = text.find(marker); at != std::string::npos; at = text.find(marker, at + 1))
		{
			const size_t value = at + marker.size();
			const size_t close = text.find('\'', value);
			if (close != std::string::npos && close < text.find('\n', value))
			{
				text.replace(value, close - value, "<hidden>");
			}
		}
	}
} // namespace secrets
