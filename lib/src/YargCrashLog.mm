// license:GPLv3+
// YARG + VPX integration: crash recorder (iOS). Compiled with ARC. Also builds on macOS, without the UIKit and
// MetricKit parts, for tests/crash-log-test.mm of j-miguel-rodriguez/vpx-yarg.

#import <Foundation/Foundation.h>
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE
#import <MetricKit/MetricKit.h>
#import <UIKit/UIKit.h>
#include <os/proc.h>
#endif

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <exception>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/loader.h>
#include <pthread.h>
#include <signal.h>
#include <string>
#include <sys/ucontext.h>
#include <typeinfo>
#include <unistd.h>

#include "YargCrashLog.h"

static void (*s_log)(const char*) = nullptr;
static std::string s_report; // About the previous run
static std::string s_statePath;

// Used by the signal handler: plain memory only
static char s_crashPath[1024];
static char s_header[4096]; // App images and their addresses, for turning addresses into functions later
static int s_headerLength = 0;
static uintptr_t s_dotnetStart = 0, s_dotnetEnd = 0;
static struct sigaction s_previous[NSIG];
static std::atomic<bool> s_crashing { false };
static pthread_t s_crashingThread;
static std::terminate_handler s_previousTerminate = nullptr;
static constexpr int kSignals[] = { SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE, SIGABRT, SIGSYS, SIGPIPE };

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Signal handler: no allocation, no lock, no Objective-C

static void Put(const int fd, const char* const text) { (void)!write(fd, text, strlen(text)); }

static void PutNumber(const int fd, uint64_t value, const int base)
{
   char digits[24];
   int i = sizeof(digits);
   digits[--i] = '\0';
   do
   {
      digits[--i] = "0123456789abcdef"[value % base];
      value /= base;
   } while (value != 0 && i > 0);
   if (base == 16)
      Put(fd, "0x");
   Put(fd, digits + i);
}

static const char* SignalName(const int sig)
{
   switch (sig)
   {
   case SIGSEGV: return "SIGSEGV (bad memory access)";
   case SIGBUS: return "SIGBUS (bad memory access)";
   case SIGILL: return "SIGILL (illegal instruction)";
   case SIGTRAP: return "SIGTRAP (failed runtime check)";
   case SIGFPE: return "SIGFPE (arithmetic)";
   case SIGABRT: return "SIGABRT (abort: uncaught exception or failed check)";
   case SIGSYS: return "SIGSYS (bad system call)";
   case SIGPIPE: return "SIGPIPE (write to a closed connection)";
   default: return "signal";
   }
}

static void Forward(const int sig, siginfo_t* const info, void* const context)
{
   const struct sigaction& previous = s_previous[sig];
   if (previous.sa_flags & SA_SIGINFO)
      previous.sa_sigaction(sig, info, context);
   else if (previous.sa_handler != SIG_DFL && previous.sa_handler != SIG_IGN)
      previous.sa_handler(sig);
}

static void OnSignal(const int sig, siginfo_t* const info, void* const context)
{
   const int savedErrno = errno;
   uintptr_t pc = 0, lr = 0, fp = 0;
#if defined(__arm64__)
   const auto& state = static_cast<ucontext_t*>(context)->uc_mcontext->__ss;
   pc = (uintptr_t)__darwin_arm_thread_state64_get_pc(state);
   lr = (uintptr_t)__darwin_arm_thread_state64_get_lr(state);
   fp = (uintptr_t)__darwin_arm_thread_state64_get_fp(state);
#endif

   // The .NET runtime of the YARG engine turns some of its own faults into C# exceptions: those are its business
   const struct sigaction& previous = s_previous[sig];
   const bool hasPrevious = (previous.sa_flags & SA_SIGINFO) ? previous.sa_sigaction != nullptr : (previous.sa_handler != SIG_DFL && previous.sa_handler != SIG_IGN);
   if (pc >= s_dotnetStart && pc < s_dotnetEnd && hasPrevious && !s_crashing)
   {
      Forward(sig, info, context);
      errno = savedErrno;
      return;
   }

   if (s_crashing.exchange(true))
   {
      if (!pthread_equal(s_crashingThread, pthread_self()))
         sleep(5); // Another thread is writing its report, and ends the process
      signal(sig, SIG_DFL);
      return;
   }
   s_crashingThread = pthread_self();

   const int fd = open(s_crashPath, O_WRONLY | O_CREAT | O_APPEND, 0644);
   if (fd >= 0)
   {
      Put(fd, SignalName(sig));
      Put(fd, ", address ");
      PutNumber(fd, (uint64_t)(uintptr_t)info->si_addr, 16);
      Put(fd, ", time ");
      PutNumber(fd, (uint64_t)time(nullptr), 10);
      char thread[64] = "";
      pthread_getname_np(pthread_self(), thread, sizeof(thread));
      Put(fd, pthread_main_np() ? ", main thread (game)" : ", thread '");
      if (!pthread_main_np())
      {
         Put(fd, thread);
         Put(fd, "'");
      }
      Put(fd, "\n");
      (void)!write(fd, s_header, (size_t)s_headerLength);

      // Follow the frame pointers, inside this thread's stack
      uintptr_t frames[64];
      int count = 0;
      frames[count++] = pc;
      const uintptr_t stackTop = (uintptr_t)pthread_get_stackaddr_np(pthread_self());
      const uintptr_t stackBottom = stackTop - pthread_get_stacksize_np(pthread_self());
      while (count < 64 && fp >= stackBottom && fp + 16 <= stackTop && (fp & 7) == 0)
      {
         const uintptr_t next = reinterpret_cast<uintptr_t*>(fp)[0];
         const uintptr_t ret = reinterpret_cast<uintptr_t*>(fp)[1] & 0x0000007FFFFFFFFFull; // Without pointer signature
         if (count == 1 && lr != 0 && (lr & 0x0000007FFFFFFFFFull) != ret)
            frames[count++] = lr & 0x0000007FFFFFFFFFull; // Leaf function: its caller is only in the link register
         if (ret == 0)
            break;
         if (count < 64)
            frames[count++] = ret;
         if (next <= fp)
            break;
         fp = next;
      }
      Put(fd, "Addresses:");
      for (int i = 0; i < count; i++)
      {
         Put(fd, " ");
         PutNumber(fd, frames[i], 16);
      }
      Put(fd, "\n");
      fsync(fd); // Safe from here on, even if looking up names fails

      for (int i = 0; i < count; i++)
      {
         PutNumber(fd, (uint64_t)i, 10);
         Dl_info where;
         if (dladdr(reinterpret_cast<void*>(frames[i]), &where) != 0 && where.dli_fname != nullptr)
         {
            const char* const slash = strrchr(where.dli_fname, '/');
            Put(fd, "  ");
            Put(fd, slash ? slash + 1 : where.dli_fname);
            Put(fd, " +");
            PutNumber(fd, frames[i] - (uintptr_t)where.dli_fbase, 16);
            if (where.dli_sname != nullptr)
            {
               Put(fd, "  ");
               Put(fd, where.dli_sname);
               Put(fd, " +");
               PutNumber(fd, frames[i] - (uintptr_t)where.dli_saddr, 10);
            }
         }
         else
         {
            Put(fd, "  ");
            PutNumber(fd, frames[i], 16);
         }
         Put(fd, "\n");
      }
      fsync(fd);
      close(fd);
   }

   // Let the crash go on: iOS then makes its own report too
   if (hasPrevious)
      Forward(sig, info, context);
   signal(sig, SIG_DFL);
   if (sig == SIGPIPE || sig == SIGSYS)
      raise(sig); // These would not happen again on return
   errno = savedErrno;
}

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Uncaught exceptions: only these know what the exception said, the abort signal that follows adds where

static void AppendToCrash(const std::string& text)
{
   if (FILE* const file = fopen(s_crashPath, "a"))
   {
      fwrite(text.data(), 1, text.size(), file);
      fclose(file);
   }
}

static void OnObjCException(NSException* exception)
{
   std::string text = std::string("Uncaught exception ") + (exception.name.UTF8String ?: "") + ": " + (exception.reason.UTF8String ?: "") + "\nThrown at:\n";
   for (NSString* line in exception.callStackSymbols)
      text += std::string(line.UTF8String ?: "") + '\n';
   AppendToCrash(text);
}

static void OnTerminate()
{
   if (const std::exception_ptr current = std::current_exception())
   {
      try
      {
         std::rethrow_exception(current);
      }
      catch (const std::exception& e)
      {
         AppendToCrash(std::string("Uncaught C++ exception ") + typeid(e).name() + ": " + e.what() + '\n');
      }
      catch (...)
      {
         // Objective-C ones are described by OnObjCException
      }
   }
   if (s_previousTerminate)
      s_previousTerminate();
   abort();
}

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// How the previous run ended

static std::string ReadFile(const std::string& path)
{
   std::string text;
   if (FILE* const file = fopen(path.c_str(), "r"))
   {
      char buffer[4096];
      for (size_t n; (n = fread(buffer, 1, sizeof(buffer), file)) > 0;)
         text.append(buffer, n);
      fclose(file);
   }
   return text;
}

#if TARGET_OS_IPHONE
static void WriteState(const char* const state)
{
   if (FILE* const file = fopen(s_statePath.c_str(), "w"))
   {
      fputs(state, file);
      fclose(file);
   }
}

// iOS's own crash reports, given to the app at one of its next launches. They also cover what no signal handler sees
// (app hung, stopped by the system).
@interface YargCrashReports : NSObject <MXMetricManagerSubscriber>
@end

@implementation YargCrashReports
- (void)didReceiveDiagnosticPayloads:(NSArray<MXDiagnosticPayload*>*)payloads
{
   for (MXDiagnosticPayload* payload in payloads)
      for (MXCrashDiagnostic* crash in payload.crashDiagnostics)
      {
         std::string text = std::string("[crash] iOS report, between ") + payload.timeStampBegin.description.UTF8String + " and " + payload.timeStampEnd.description.UTF8String + ": build "
            + (crash.applicationVersion.UTF8String ?: "") + ", exception type " + (crash.exceptionType.stringValue.UTF8String ?: "none") + ", code "
            + (crash.exceptionCode.stringValue.UTF8String ?: "none") + ", signal " + (crash.signal.stringValue.UTF8String ?: "none") + ", reason: " + (crash.terminationReason.UTF8String ?: "none")
            + ", memory: " + (crash.virtualMemoryRegionInfo.UTF8String ?: "none") + "\n";
         NSString* const json = [[NSString alloc] initWithData:crash.callStackTree.JSONRepresentation encoding:NSUTF8StringEncoding];
         text += json.UTF8String ?: "";
         s_log(text.c_str());
      }
}
@end
#endif

extern "C" void YargCrashLog_ReportPreviousRun(void)
{
   if (s_log && !s_report.empty())
      s_log(s_report.c_str());
}

extern "C" void YargCrashLog_Install(const char* folder, void (*log)(const char*))
{
   if (s_log != nullptr)
      return;
   s_log = log;
   const std::string base = std::string(folder) + '/';
   s_statePath = base + "run-state.txt";
   strlcpy(s_crashPath, (base + "last-crash.txt").c_str(), sizeof(s_crashPath));

   if (const std::string crash = ReadFile(s_crashPath); !crash.empty())
      s_report = "[crash] The previous run crashed:\n" + crash;
   else if (ReadFile(s_statePath) == "on screen")
      s_report = "[crash] The previous run ended while on screen, without a crash signal: stopped by iOS (out of memory, or hung) or by hand";
   rename(s_crashPath, (base + "previous-crash.txt").c_str()); // Kept until the next one
   YargCrashLog_ReportPreviousRun();

   // Our own images: name, address, build id
   const std::string bundle = NSBundle.mainBundle.bundlePath.UTF8String ?: "";
   for (uint32_t i = 0; i < _dyld_image_count(); i++)
   {
      const char* const name = _dyld_get_image_name(i);
      const auto* const header = reinterpret_cast<const mach_header_64*>(_dyld_get_image_header(i));
      if (name == nullptr || header == nullptr || strstr(name, bundle.c_str()) == nullptr)
         continue;
      const char* const slash = strrchr(name, '/');
      const char* const shortName = slash ? slash + 1 : name;
      if (strstr(shortName, "yargcore") != nullptr)
      {
         unsigned long size = 0;
         s_dotnetStart = (uintptr_t)getsegmentdata(header, "__TEXT", &size);
         s_dotnetEnd = s_dotnetStart + size;
      }
      char uuid[33] = "?";
      const auto* command = reinterpret_cast<const load_command*>(header + 1);
      for (uint32_t c = 0; c < header->ncmds; c++)
      {
         if (command->cmd == LC_UUID)
            for (int b = 0; b < 16; b++)
               snprintf(uuid + 2 * b, 3, "%02X", reinterpret_cast<const uuid_command*>(command)->uuid[b]);
         command = reinterpret_cast<const load_command*>(reinterpret_cast<const char*>(command) + command->cmdsize);
      }
      if (s_headerLength < (int)sizeof(s_header) - 1)
         s_headerLength += snprintf(s_header + s_headerLength, sizeof(s_header) - (size_t)s_headerLength, "Image %s at 0x%llx, build id %s\n", shortName, (unsigned long long)header, uuid);
      if (s_headerLength > (int)sizeof(s_header) - 1)
         s_headerLength = (int)sizeof(s_header) - 1;
   }
   s_log((std::string("[crash] Crash recorder on\n") + s_header).c_str());

   NSSetUncaughtExceptionHandler(&OnObjCException);
   s_previousTerminate = std::set_terminate(&OnTerminate);

   static char stack[64 * 1024]; // So that a stack overflow of this thread can be reported too
   stack_t alternate = {};
   alternate.ss_sp = stack;
   alternate.ss_size = sizeof(stack);
   sigaltstack(&alternate, nullptr);
   for (const int sig : kSignals)
   {
      sigaction(sig, nullptr, &s_previous[sig]);
      if (!(s_previous[sig].sa_flags & SA_SIGINFO) && s_previous[sig].sa_handler == SIG_IGN)
         continue;
      struct sigaction action = {};
      action.sa_sigaction = &OnSignal;
      action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
      sigemptyset(&action.sa_mask);
      sigaction(sig, &action, nullptr);
   }

#if TARGET_OS_IPHONE
   dispatch_async(dispatch_get_main_queue(), ^{
      if (UIApplication.sharedApplication.applicationState == UIApplicationStateActive)
         WriteState("on screen");
      else
         WriteState("away");
      NSNotificationCenter* const center = NSNotificationCenter.defaultCenter;
      [center addObserverForName:UIApplicationDidBecomeActiveNotification object:nil queue:nil usingBlock:^(NSNotification*) { WriteState("on screen"); }];
      [center addObserverForName:UIApplicationWillResignActiveNotification object:nil queue:nil usingBlock:^(NSNotification*) { WriteState("away"); }];
      [center addObserverForName:UIApplicationWillTerminateNotification object:nil queue:nil usingBlock:^(NSNotification*) { WriteState("away"); }];
      [center addObserverForName:UIApplicationDidReceiveMemoryWarningNotification object:nil queue:nil usingBlock:^(NSNotification*) {
         s_log((std::string("[crash] iOS memory warning, ") + std::to_string(os_proc_available_memory() / (1024 * 1024)) + " MB left for the app").c_str());
      }];
      static YargCrashReports* reports;
      reports = [[YargCrashReports alloc] init];
      [MXMetricManager.sharedManager addSubscriber:reports];
      [reports didReceiveDiagnosticPayloads:MXMetricManager.sharedManager.pastDiagnosticPayloads];
   });
#endif
}
