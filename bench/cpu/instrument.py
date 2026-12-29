"""Build an instrumented copy without editing the checkout or the system image."""

import os
import shutil
from pathlib import Path

cap, dst = (Path(os.environ[k]) for k in ("cap", "w"))
work = dst / "source"
for directory in ["runtime", "linux", "include", "tools", "scheduler"]:
    shutil.copytree(cap / directory, work / directory, dirs_exist_ok=True)
(work / "build").mkdir(exist_ok=True)
zydis = work / "build/zydis"
if not zydis.exists():
    zydis.symlink_to(cap / "build/zydis")
shutil.copy2(Path(__file__).with_name("monitor.cc"), work / "runtime/monitor.cc")


def edit(path, old, new):
    text = path.read_text()
    if text.count(old) != 1:
        raise ValueError((path, old))
    path.write_text(text.replace(old, new))


edit(work / "runtime/Makefile", "SRC_CC = main.cc", "SRC_CC = monitor.cc main.cc")
edit(
    work / "runtime/main.cc",
    "int main(int argc, char **argv)\n{",
    """int monitor();
int main(int argc, char **argv)
{
    if (argc==2 && !std::strcmp(argv[1],"--cpu-trace")) return monitor();""",
)
edit(
    work / "linux/guest.h",
    "namespace Capcomp {",
    """extern "C" void cpu_event(unsigned, unsigned, unsigned, char const *);
namespace Capcomp {""",
)
tls = work / "linux/syscalls/tls.cc"
edit(
    tls,
    "    auto utcb = l4_utcb();",
    """    auto &t = *context.thread;
    cpu_event(0, t.process->pid, t.tid, t.comm.data());
    auto utcb = l4_utcb();""",
)
edit(
    tls,
    "void unbind_execution(Execution_context &context)\n{",
    """void unbind_execution(Execution_context &context)
{
    cpu_event(2, 0, 0, nullptr);""",
)
edit(
    work / "linux/syscalls/proc.cc",
    "        thread.comm = name;",
    """        thread.comm = name;
        cpu_event(1, thread.process->pid, thread.tid, name.data());""",
)
edit(
    work / "linux/syscalls/fork.cc",
    "        if (!rights) continue;",
    """        if (!std::strcmp(cap->name, "cpu_trace")) rights = L4_CAP_FPAGE_RS;
        if (!rights) continue;""",
)
for file in ["android.cfg", "system.lua"]:
    shutil.copy2(Path("boot") / file, dst / file)
edit(
    dst / "android.cfg",
    "local gpu = loader:new_channel()",
    """local trace = loader:new_channel()
local monitor = loader:startv({caps={cpu_trace=trace:svr()},scheduler=L4.Env.scheduler:m("rws")},
    "rom/capcomp-runtime","--cpu-trace")
local gpu = loader:new_channel()""",
)
edit(dst / "android.cfg", "local caps = {", 'local caps = { cpu_trace = trace:m("rs"),')
edit(
    dst / "system.lua",
    "  local owner\n",
    '  caps.cpu_trace = L4.Env.cpu_trace:m("rs")\n  local owner\n',
)
# Internal capcomp and Binder workers have no Linux TID. Keep them in a
# separate group under their native task instead of attributing them to main.
execution = work / "linux/syscalls/execution.cc"
edit(
    execution,
    "long create_native_thread(pthread_t *id,",
    """namespace {
struct Helper_start { void *(*entry)(void *); void *argument; };
void *sample_helper(void *data)
{
    auto start = *static_cast<Helper_start *>(data);
    delete static_cast<Helper_start *>(data);
    cpu_event(0, 0, 0, "[helper]");
    auto result = start.entry(start.argument);
    cpu_event(2, 0, 0, nullptr);
    return result;
}
}
long create_native_thread(pthread_t *id,""",
)
edit(
    execution,
    "    int error = pthread_create(id, &attributes, entry, argument);",
    """    auto start = guest_thread ? nullptr : new Helper_start{entry, argument};
    int error = start ? pthread_create(id, &attributes, sample_helper, start)
                      : pthread_create(id, &attributes, entry, argument);
    if (error) delete start;""",
)

# Use unique SDK install names as L4Re shares its bin and lib directories
# across packages, even when their object directories are disjoint.
for relative in ("runtime/Makefile", "linux/Makefile", "scheduler/Makefile", "tools/build.sh"):
    path = work / relative
    text = path.read_text().replace("capcomp-runtime", "capcomp-cpu-runtime")
    text = text.replace("scheduler-proxy", "cpu-scheduler-proxy")
    path.write_text(text.replace("libcapcomp-linux.p.a", "libcapcomp-cpu-linux.p.a"))
