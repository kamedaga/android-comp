#pragma once

#include "task.h"

namespace Capcomp {
struct Binder_device;
void binder_thread_exit(uint32_t tid);
void finish_binder_receiver();

// /dev/binderの存在は起動時に受領した通信Capabilityに従う。
bool binder_available();
}
