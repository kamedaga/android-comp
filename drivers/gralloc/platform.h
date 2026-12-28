#pragma once
#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <poll.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern "C" bool ABinderProcess_setThreadPoolMaxThreadCount(uint32_t);
extern "C" binder_status_t ABinderProcess_setupPolling(int *);
extern "C" binder_status_t ABinderProcess_handlePolledCommands();

extern "C" binder_exception_t AServiceManager_addService(AIBinder *, const char *);
extern "C" void AIBinder_markVintfStability(AIBinder *);
inline void require(bool ok, const char *what)
{
  if (!ok) {
    fprintf(stderr, "Graphics failed: %s\n", what);
    exit(1);
  }
}

inline AIBinder_Class *interface(const char *name, AIBinder_Class_onTransact cb)
{
  return AIBinder_Class_define(name, [](void *p) { return p; }, [](void *) {}, cb);
}

inline int start_polling()
{
  int fd = -1;
  require(ABinderProcess_setThreadPoolMaxThreadCount(0) &&
          ABinderProcess_setupPolling(&fd) == STATUS_OK, "Binder polling");
  return fd;
}

inline void dispatch_one(int fd)
{
  pollfd event{fd, POLLIN, 0};
  require(poll(&event, 1, -1) == 1 &&
          ABinderProcess_handlePolledCommands() == STATUS_OK, "Binder dispatch");
}
