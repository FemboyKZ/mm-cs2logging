#include "secrets.h"

#include <atomic>
#include <cstring>
#include <mutex>

namespace secrets
{
	namespace
	{
		constexpr char kHidden[] = "<hidden>";
		constexpr char kLogonToken[] = "logon token '";
		// libengine2 logs each rcon command whole.
		constexpr char kRcon[] = "rcon from \"";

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

		// Command, cvar and launch parameter names ignore case.
		bool EqualsLoosely(const char *name, size_t length, const char *word)
		{
			size_t i = 0;
			for (; i < length && word[i] && Lower(name[i]) == Lower(word[i]); i++)
			{
			}
			return i == length && !word[i];
		}

		// Published by the size: signal handlers read it without a lock.
		char g_added[16384];
		std::atomic<size_t> g_addedSize {0};

		bool IsAdded(const char *name, size_t length)
		{
			const size_t size = g_addedSize.load(std::memory_order_acquire);
			for (size_t at = 0; at < size; at += std::strlen(g_added + at) + 1)
			{
				if (EqualsLoosely(name, length, g_added + at))
				{
					return true;
				}
			}
			return false;
		}

		// Between _ or - and either end: "pass" anywhere would also match bypass, overpass and passive.
		bool HasPart(const char *name, size_t length, const char *part)
		{
			for (size_t at = 0; at < length;)
			{
				size_t end = at;
				while (end < length && !IsSeparator(name[end]))
				{
					end++;
				}
				if (EqualsLoosely(name + at, end - at, part))
				{
					return true;
				}
				at = end + 1;
			}
			return false;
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
			for (const char *part : {"pass", "passwd", "pwd"})
			{
				if (HasPart(name, length, part))
				{
					return true;
				}
			}
			// dathost_game_server_id is DatHost's own launch parameter, not a cvar.
			return EqualsLoosely(name, length, "sv_setsteamaccount") || EqualsLoosely(name, length, "dathost_game_server_id")
				   || IsAdded(name, length);
		}

		// end if there is none. A quoted argument may hold a name and its value (alias x "sv_password y").
		size_t AfterSecretName(const char *text, size_t at, size_t end)
		{
			auto isDelimiter = [](char c) { return IsSpace(c) || std::strchr("\"';,:=(){}", c); };
			while (at < end)
			{
				while (at < end && isDelimiter(text[at]))
				{
					at++;
				}
				size_t start = at;
				while (at < end && !isDelimiter(text[at]))
				{
					at++;
				}
				while (start < at && (text[start] == '-' || text[start] == '+'))
				{
					start++;
				}
				if (start < at && IsSecret(text + start, at - start))
				{
					while (at < end && (text[at] == '"' || text[at] == ';'))
					{
						at++;
					}
					while (at < end && IsSpace(text[at]))
					{
						at++;
					}
					return at;
				}
			}
			return end;
		}

		// Of a word, or a quoted string.
		size_t ValueEnd(const char *text, size_t size, size_t value)
		{
			size_t end = value;
			if (end < size && text[end] == '"')
			{
				const size_t close = Find(text, size, value + 1, '"');
				end = close < Find(text, size, value + 1, '\n') ? close + 1 : value + 1;
			}
			while (end < size && !IsSpace(text[end]))
			{
				end++;
			}
			return end;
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
			return ValueEnd(text, size, value);
		}

		// tier0's severity tag, "(warning)", and the engine history's "<n>(<time>):".
		bool IsLinePrefix(const char *word, size_t length)
		{
			return length >= 2 && ((word[0] == '(' && word[length - 1] == ')') || (word[length - 2] == ')' && word[length - 1] == ':'));
		}

		// Passes the text to emit in pieces, with each secret value replaced by <hidden>. Allocates nothing.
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
			// Before a line's first word, past its timestamp, [tags], severity and the history's "<n>(<time>):".
			bool lead = true;
			while (pos < size)
			{
				while (pos < size && IsSpace(text[pos]))
				{
					lead |= text[pos] == '\n';
					pos++;
				}
				const size_t start = pos;
				while (pos < size && !IsSpace(text[pos]))
				{
					pos++;
				}
				if (start == size)
				{
					break;
				}
				const bool first = lead;
				if (lead)
				{
					const size_t lineEnd = Find(text, size, start, '\n');
					// The timestamp's tag holds a space.
					const size_t close = text[start] == '[' ? Find(text, lineEnd, start, ']') : lineEnd;
					if (close < lineEnd)
					{
						pos = close + 1;
						continue;
					}
					if (IsLinePrefix(text + start, pos - start))
					{
						continue;
					}
					lead = false;
				}
				const size_t nameStart = text[start] == '"' ? start + 1 : start;
				const size_t nameEnd = pos > nameStart && text[pos - 1] == '"' ? pos - 1 : pos;
				// -name=value, else nameEnd.
				const size_t equals = Find(text, nameEnd, nameStart, '=');
				const size_t markerLength = sizeof(kLogonToken) - 1;
				const size_t rconLength = sizeof(kRcon) - 1;
				if (size - start >= rconLength && std::memcmp(text + start, kRcon, rconLength) == 0)
				{
					const size_t lineEnd = Find(text, size, start, '\n');
					const size_t close = Find(text, size, start + rconLength, '"');
					if (close + 2 <= lineEnd && text[close + 1] == ':')
					{
						size_t end = lineEnd;
						while (end > close + 2 && text[end - 1] == '\r')
						{
							end--;
						}
						const size_t value = AfterSecretName(text, close + 2, end);
						if (value < end)
						{
							hide(value, end);
						}
					}
					pos = lineEnd;
				}
				// The engine's own "Logging into Steam gameserver account with logon token 'ABCDEF12xxxx...'" keeps 8 characters.
				else if (size - start >= markerLength && std::memcmp(text + start, kLogonToken, markerLength) == 0)
				{
					const size_t value = start + markerLength;
					const size_t close = Find(text, size, value, '\'');
					if (close < Find(text, size, value, '\n'))
					{
						hide(value, close);
						pos = close;
					}
				}
				else if (nameEnd - nameStart >= 2 && (text[nameStart] == '-' || text[nameStart] == '+')
						 && IsSecret(text + nameStart + 1, equals - nameStart - 1))
				{
					size_t value = equals + 1;
					const size_t end = equals < nameEnd ? ValueEnd(text, size, value) : ParameterValue(text, size, pos, value);
					if (end > value)
					{
						hide(value, end);
						pos = end;
					}
				}
				// tier0 prints a cvar asked for by name as "name = value ( def. ... )", protected or not.
				else if (pos > start && size - pos >= 3 && std::memcmp(text + pos, " = ", 3) == 0 && IsSecret(text + nameStart, nameEnd - nameStart))
				{
					const size_t value = pos + 3;
					const size_t newline = Find(text, size, value, '\n');
					// The last " (" on the line: the value may hold one too.
					size_t end = newline;
					for (size_t at = newline; at >= value + 2; at--)
					{
						if (text[at - 2] == ' ' && text[at - 1] == '(')
						{
							end = at - 2;
							break;
						}
					}
					hide(value, end);
					pos = end;
				}
				// tier0's cvarlist ("name   : value   : flags : help") and find ("name   value   default   flags   help") rows show
				// every value, protected or not. Names with a _ only: "Token refreshed" is no row.
				else if (first && Find(text, pos, start, '_') < pos && IsSecret(text + start, pos - start))
				{
					size_t lineEnd = Find(text, size, pos, '\n');
					while (lineEnd > pos && text[lineEnd - 1] == '\r')
					{
						lineEnd--;
					}
					size_t at = pos;
					while (at < lineEnd && text[at] == ' ')
					{
						at++;
					}
					if (at > pos && at < lineEnd && text[at] != '=')
					{
						size_t value = at;
						size_t end = lineEnd;
						if (text[at] == ':' && at + 1 < lineEnd && text[at + 1] == ' ')
						{
							value = at + 2;
							for (end = value; end + 3 <= lineEnd && std::memcmp(text + end, " : ", 3) != 0; end++)
							{
							}
							end = end + 3 <= lineEnd ? end : lineEnd;
						}
						hide(value, end);
						pos = end;
					}
				}
			}
			emit(text + copied, size - copied);
		}
	} // namespace

	bool IsSecretName(const char *name)
	{
		return IsSecret(name, std::strlen(name));
	}

	void AddSecretName(const char *name)
	{
		static std::mutex writer;
		std::lock_guard<std::mutex> lock(writer);
		const size_t length = std::strlen(name);
		const size_t size = g_addedSize.load(std::memory_order_relaxed);
		if (IsSecret(name, length) || size + length + 1 > sizeof(g_added))
		{
			return;
		}
		std::memcpy(g_added + size, name, length + 1);
		g_addedSize.store(size + length + 1, std::memory_order_release);
	}

	void RedactCommand(std::string &line)
	{
		const size_t value = AfterSecretName(line.data(), 0, line.size());
		if (value < line.size())
		{
			line.replace(value, std::string::npos, kHidden);
		}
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
