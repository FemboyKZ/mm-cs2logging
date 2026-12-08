#include "secrets.h"

#include <cstring>

namespace secrets
{
	namespace
	{
		constexpr char kHidden[] = "<hidden>";
		constexpr char kLogonToken[] = "logon token '";

		// ASCII only: the locale's tolower and isspace are not safe in a signal handler.
		char Lower(char c)
		{
			return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
		}

		bool IsSpace(char c)
		{
			return c == ' ' || (c >= '\t' && c <= '\r');
		}

		size_t Find(const char *text, size_t size, size_t from, char c)
		{
			const void *found = from < size ? std::memchr(text + from, c, size - from) : nullptr;
			return found ? static_cast<const char *>(found) - text : size;
		}

		bool IsSeparator(char c)
		{
			return c == '_' || c == '-';
		}

		// Case and _ or - ignored: "apikey" matches kz_api_key, "authkey" auth_key.
		bool ContainsLoosely(const char *name, size_t length, const char *part)
		{
			for (size_t at = 0; at < length; at++)
			{
				const char *p = part;
				for (size_t i = at; *p && i < length; i++)
				{
					if (IsSeparator(name[i]))
					{
						continue;
					}
					if (Lower(name[i]) != *p)
					{
						break;
					}
					p++;
				}
				if (!*p)
				{
					return true;
				}
			}
			return false;
		}

		bool Equals(const char *name, size_t length, const char *word)
		{
			return std::strlen(word) == length && std::memcmp(name, word, length) == 0;
		}

		bool IsSecret(const char *name, size_t length)
		{
			for (const char *part : {"password", "token", "authkey", "apikey", "secret", "webhook"})
			{
				if (ContainsLoosely(name, length, part))
				{
					return true;
				}
			}
			// dathost_game_server_id is DatHost's own launch parameter, not a cvar.
			return Equals(name, length, "sv_setsteamaccount") || Equals(name, length, "dathost_game_server_id");
		}

		// The value after a secret -name or +name: the next word, or a quoted string, unless it is the next parameter.
		// Returns the value's end, nameEnd if there is none.
		size_t ParameterValue(const char *text, size_t size, size_t nameEnd, size_t &value)
		{
			value = nameEnd;
			while (value < size && (text[value] == ' ' || text[value] == '\t'))
			{
				value++;
			}
			if (value == nameEnd || value >= size || text[value] == '\n' || text[value] == '\r' || text[value] == '-' || text[value] == '+')
			{
				return nameEnd;
			}
			size_t end = value + 1;
			if (text[value] == '"')
			{
				const size_t close = Find(text, size, value + 1, '"');
				if (close < Find(text, size, value + 1, '\n'))
				{
					end = close + 1;
				}
			}
			while (end < size && !IsSpace(text[end]))
			{
				end++;
			}
			return end;
		}

		// Hands emit the text in pieces, with each secret value replaced by <hidden>. Allocates nothing.
		template<typename Emit>
		void Scan(const char *text, size_t size, Emit emit)
		{
			size_t copied = 0;
			auto hide = [&](size_t start, size_t end)
			{
				emit(text + copied, start - copied);
				emit(kHidden, sizeof(kHidden) - 1);
				copied = end;
			};

			size_t pos = 0;
			while (pos < size)
			{
				while (pos < size && IsSpace(text[pos]))
				{
					pos++;
				}
				const size_t start = pos;
				while (pos < size && !IsSpace(text[pos]))
				{
					pos++;
				}
				const size_t markerLength = sizeof(kLogonToken) - 1;
				// The engine's own "Logging into Steam gameserver account with logon token 'ABCDEF12xxxx...'" keeps 8 characters.
				if (size - start >= markerLength && std::memcmp(text + start, kLogonToken, markerLength) == 0)
				{
					const size_t value = start + markerLength;
					const size_t close = Find(text, size, value, '\'');
					if (close < Find(text, size, value, '\n'))
					{
						hide(value, close);
						pos = close;
					}
				}
				else if (pos - start >= 2 && (text[start] == '-' || text[start] == '+') && IsSecret(text + start + 1, pos - start - 1))
				{
					size_t value;
					const size_t end = ParameterValue(text, size, pos, value);
					if (end != pos)
					{
						hide(value, end);
						pos = end;
					}
				}
				// tier0 prints a cvar asked for by name as "name = value ( def. ... )", protected or not.
				else if (pos > start && size - pos >= 3 && std::memcmp(text + pos, " = ", 3) == 0 && IsSecret(text + start, pos - start))
				{
					const size_t value = pos + 3;
					const size_t newline = Find(text, size, value, '\n');
					size_t end = value;
					while (end < newline && !(text[end] == ' ' && end + 1 < size && text[end + 1] == '('))
					{
						end++;
					}
					hide(value, end);
					pos = end;
				}
			}
			emit(text + copied, size - copied);
		}
	} // namespace

	bool IsSecretName(const char *name)
	{
		return IsSecret(name, std::strlen(name));
	}

	void Redact(std::string &text)
	{
		bool hidden = false;
		Scan(text.data(), text.size(), [&hidden](const char *data, size_t) { hidden |= data == kHidden; });
		if (!hidden)
		{
			return;
		}
		std::string out;
		out.reserve(text.size());
		Scan(text.data(), text.size(), [&out](const char *data, size_t size) { out.append(data, size); });
		text.swap(out);
	}

	void Redact(const char *text, size_t size, void (*sink)(void *context, const char *data, size_t size), void *context)
	{
		Scan(text, size,
			 [&](const char *data, size_t length)
			 {
				 if (length)
				 {
					 sink(context, data, length);
				 }
			 });
	}
} // namespace secrets
