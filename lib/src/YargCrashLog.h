// license:GPLv3+
// YARG + VPX integration: records what crashed the app, and reports it in the log of the next run. See
// docs/ios-crash-log.md of j-miguel-rodriguez/vpx-yarg.

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// folder: writable, holds last-crash.txt. log: called with whole messages, from any thread.
void YargCrashLog_Install(const char* folder, void (*log)(const char* message));

// Logs how the previous run ended, if it ended badly. Called again when the log is reset.
void YargCrashLog_ReportPreviousRun(void);

#ifdef __cplusplus
}
#endif
