local storage = ...
local L4 = require("L4")
local loader = L4.default_loader
local launch = dofile("rom/launcher.lua")
local policy = launch.policy
local rom, ns = launch.files.rom, launch.files.namespace
local context = loader:new_channel()
local log = L4.Env.user_factory:create(L4.Proto.Log, "logdw", "blue")
local launcher = loader:new_channel()
local issuer = loader:new_channel()
local spawn = loader:new_channel()
local fixture_caps = {
  linux_binder = context:m("rs"), android_log = log:m("r"),
  launcher = launcher:m("rwsc"), app_issuer = issuer:m("rwsc"),
  zygote_spawn = spawn:m("rwsc"), app_launcher = loader:new_channel():m("rwsc"),
  app_memory = policy.memory(16),
  app_tmp = L4.Env.user_factory:create(L4.Proto.Dataspace, 4096):m("rw"),
  app_start = L4.Env.factory:create(L4.Proto.Semaphore):m("rs"),
  app_files = ns({["data.dirs"] = rom("app.dirs")}),
}
if storage then
  fixture_caps.f2fs = storage:m("rs")
  fixture_caps.app_files = ns({["data.dirs"] = rom("app.dirs"), storage = ns({}),
                               mnt = ns({user = ns({["0"] = ns({})})})})
end
local fixture = loader:startv({caps = fixture_caps}, "rom/android-test-launcher")
local properties = L4.Env.user_factory:create(L4.Proto.Dataspace, 128 * 1024)
local changed = L4.Env.factory:create(L4.Proto.Semaphore)
local sockets = loader:create_namespace({})
local lmkd = loader:create_namespace({})
local dirs = L4.Env.user_factory:create(L4.Proto.Dataspace, 64 * 1024)
local files = ns({
  dev = ns({ __properties__ = properties:m("r") }),
  sys = ns({ fs = ns({ selinux = ns({access = rom("access.rules"), status = rom("access.rules")}) }) }),
  system = ns({ ["build.prop"] = rom("build.prop") }),
  storage = ns({}),
  mnt = ns({user = ns({["0"] = ns({fixture = rom("build.prop")})})}),
  ["data.dirs"] = rom("data.dirs")
})
local function start(role)
  local modules = (role == "app" or role == "reader" or role == "transfer") and {"android", "binder"} or {"android"}
  local caps = policy.guest(16, modules)
  policy.allow_fork(caps, 12)
  caps.linux_stdout = L4.Env.user_factory:create(L4.Proto.Log, role, "green"):m("r")
  caps.linux_files = files
  caps.linux_dirs = dirs:m("rw")
  caps.linux_sockets = sockets:m("rws")
  caps.android_log = log:m("r")
  local function guest(...)
    local output = L4.Env.user_factory:create(L4.Proto.Log, role .. "-log", "yellow"):m("r")
    return launch.start("android-linux", caps, {...}, {role}, output)
  end
  if role == "app" or role == "transfer" then
    if storage then caps.f2fs = storage:m("rs") end
    caps.launcher = launcher:m("rs")
    caps.binder_mgr = context:m("rwsc")
    caps.linux_binder = context:m("rs")
    caps.zygote_spawn = spawn:m("rs")
    return guest("--quiet-startup", "--block-suspend",
                 "--env", "CAPCOMP_COMPACT_LOG=1")
  end
  if role == "boot" then
    caps.linux_kmsg = log:m("r")
    return guest("--boot-log", "--kmsg")
  end
  if role == "legacy" then
    caps.linux_sockets = loader:create_namespace({}):m("rws")
    return guest("--compact-log", "--sys-nice", "--priority", "-20", "--zygote-sockets",
                 "--task-profile", "ProcessCapacityHigh", "--task-profile", "MaxPerformance",
                 "--netd-sockets", "--seqpacket-socket", "lmkd")
  end
  if role == "writer" then
    caps.launcher = launcher:m("r")
    caps.lmkd_sockets = lmkd:m("rws")
    caps.prop_writer = properties:m("rw")
    caps.prop_notify0 = changed:m("r")
    return guest("--quiet-startup", "--block-suspend",
                 "--env", "CAPCOMP_SOCKET=stream:zygote",
                 "--env", "CAPCOMP_SOCKET=seqpacket:lmkd")
  end
  caps.app_issuer = issuer:m("r")
  caps.lmkd_sockets = lmkd:m("rs")
  caps.prop_changed = changed:m("rs")
  return guest("--compact-log")
end
local failed = 0
local function wait(role, task)
  local status = task:wait()
  print(string.format("[capcomp-result] case=%s status=%s", role, tostring(status)))
  if status ~= 0 then failed = failed + 1 end
end
if storage then
  wait("transfer", start("transfer"))
  return failed == 0
end
wait("boot", start("boot"))
wait("legacy", start("legacy"))
wait("app", start("app"))
local writer = start("writer")
local reader = start("reader")
wait("writer", writer)
wait("reader", reader)
print(string.format("[capcomp-suite] complete cases=5 failed=%d", failed))
