#include "launch.h"
#include "android.h"
#include "../include/scheduling.h"
#include <l4/re/env>
#include <l4/sys/semaphore>
#include <cstring>
#include <fcntl.h>

namespace Capcomp {
namespace {
bool zygote, netd, sys_nice, high_performance;
char const *packet_socket;
}

int launcher_option(int argc, char **argv, bool &verbose)
{
    if (!std::strcmp(argv[0], "--zygote-sockets")) zygote = true;
    else if (!std::strcmp(argv[0], "--sys-nice")) sys_nice = true;
    else if (!std::strcmp(argv[0], "--task-profile") && argc >= 2 && !std::strcmp(argv[1], "HighPerformance")) {
        high_performance = true;
        return 2;
    }
    else if (!std::strcmp(argv[0], "--netd-sockets")) netd = true;
    else if (!std::strcmp(argv[0], "--compact-log") || !std::strcmp(argv[0], "--boot-log")) {
        android_log_mode = !std::strcmp(argv[0], "--boot-log") ? Log_mode::Boot : Log_mode::Compact;
        verbose = false;
    } else if (!std::strcmp(argv[0], "--seqpacket-socket")) {
        if (argc < 2 || !argv[1][0]) fail("Expected a control socket name");
        packet_socket = argv[1];
        return 2;
    } else return 0;
    return 1;
}

void configure_launcher(Thread_state &thread, Environment *environment)
{
    configure_identity(thread, !environment);
    if (!environment) {
        android_log_mode = static_cast<Log_mode>(android_setup().settings & Log_mode_mask);
        return;
    }
    auto ready = L4Re::Env::env()->get_cap<L4::Semaphore>("wait_for_service");
    if (ready.is_valid() && l4_error(ready->down(L4_IPC_NEVER)) < 0)
        fail("Cannot wait for service");
    auto &process = *thread.process;
    if (sys_nice) {
        process.allow_realtime = true;
        process.nice_limit[0] = process.nice_limit[1] = 40;
    }
    if (high_performance) thread.scheduling_group = Scheduling::Foreground;
    if (zygote) {
        process.files->limit = Max_fds;
        process.nice_limit[0] = process.nice_limit[1] = 40;
        for (int i = 0; i < 3; ++i) {
            auto fd = process.files->get(i);
            fd->object = std::make_shared<File_object>();
            fd->object->kind = File_object::Kind::Null;
            fd->flags = O_RDWR;
        }
        environment->push_back("CAPCOMP_SOCKET=stream:zygote");
        environment->push_back("CAPCOMP_SOCKET=stream:usap_pool_primary");
    }
    if (netd) {
        environment->push_back("CAPCOMP_SOCKET=stream:dnsproxyd");
        environment->push_back("CAPCOMP_SOCKET=stream:fwmarkd");
    }
    if (packet_socket) environment->push_back(std::string("CAPCOMP_SOCKET=seqpacket:") + packet_socket);
}
}
