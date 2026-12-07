#ifndef _INCLUDE_CS2LOGGING_FATAL_SIGNALS_H_
#define _INCLUDE_CS2LOGGING_FATAL_SIGNALS_H_

class ConsoleLog;

// Logs crashes with the crashing thread's stack, and stop signals with their sender. Linux only.
namespace fatal_signals
{
	void Start(ConsoleLog &log);
	void Stop();
} // namespace fatal_signals

#endif // _INCLUDE_CS2LOGGING_FATAL_SIGNALS_H_
