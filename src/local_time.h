#ifndef _INCLUDE_CS2LOGGING_LOCAL_TIME_H_
#define _INCLUDE_CS2LOGGING_LOCAL_TIME_H_

#include <ctime>

inline std::tm LocalTime(std::time_t t)
{
	std::tm tm {};
#ifdef _WIN32
	localtime_s(&tm, &t);
#else
	localtime_r(&t, &tm);
#endif
	return tm;
}

#endif // _INCLUDE_CS2LOGGING_LOCAL_TIME_H_
