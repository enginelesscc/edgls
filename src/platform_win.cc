// Copyright 2017-2018 ccls Authors
// SPDX-License-Identifier: Apache-2.0

#if defined(_WIN32)
#include "platform.hh"

#include "utils.hh"

#include <Windows.h>
#include <direct.h>
#include <fcntl.h>
#include <io.h>

#include <sys/stat.h>
#include <sys/types.h>

#include <algorithm>
#include <string>
#include <thread>

namespace ccls {
namespace pipeline {
void threadEnter();
void threadLeave();
}

std::string normalizePath(llvm::StringRef path) {
  TCHAR buffer[MAX_PATH] = TEXT("");
  TCHAR **lpp_part = {NULL};

  std::string result(path);
  if (GetFullPathName(result.c_str(), MAX_PATH, buffer, lpp_part) != 0)
    result = buffer;

  std::replace(result.begin(), result.end(), '\\', '/');
  // Normalize drive letter.
  if (result.size() > 1 && result[0] >= 'a' && result[0] <= 'z' && result[1] == ':')
    result[0] = toupper(result[0]);
  return result;
}

void freeUnusedMemory() {}

// TODO Wait for debugger to attach
void traceMe() {}

void setBackgroundIndexerPriority() {
  // Windows background mode also throttles paging and file I/O. Lower just
  // the CPU priority so the parser can keep its working set resident.
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
}

void spawnThread(void *(*fn)(void *), void *arg) {
  // Match the POSIX implementation: the worker releases this registration
  // when it exits, and shutdown waits for all registered workers.
  pipeline::threadEnter();
  std::thread worker;
  try {
    worker = std::thread(fn, arg);
  } catch (...) {
    pipeline::threadLeave();
    throw;
  }
  try {
    worker.detach();
  } catch (...) {
    if (worker.joinable())
      worker.join();
    throw;
  }
}
} // namespace ccls

#endif
