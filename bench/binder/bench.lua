local L4 = require("L4")
local launch = dofile("rom/launcher.lua")
local context = L4.default_loader:new_channel()
local pool = tonumber(arg[1])
local clients = pool and 8 or 1
local function start(role, pid, id)
  local memory = launch.policy.memory(32)
  local factory = L4.Env.factory:create(L4.Proto.Factory, 8 * 1024 * 1024):m("rws")
  local cpu = arg[2] == "spread" and id or nil
  local scheduler
  if L4.Env.placement then
    scheduler = L4.Env.placement:m("rs")
  else
    scheduler = L4.default_loader:create_sched_proxy({prio_limit = 2, prio_offset = 0, cpus = L4.Cpu_set:new(cpu)}):m("rs")
  end
  local env = {
    loader = L4.Loader.new({mem = memory, rm_fab = memory, factory = factory, default_caps = {}}),
    scheduler = scheduler,
  }
  local caps = launch.policy.guest(64, {"android", "binder"})
  local endpoint, owner = launch.policy.principal(0, pid, "u:r:bench:s0")
  caps.launcher = endpoint
  caps.linux_stdout = L4.Env.user_factory:create(L4.Proto.Log, role, "green"):m("r")
  if role == "server" then
    caps.binder_mgr = context:m("rwsc")
    if pool then caps.linux_process = launch.policy.memory(8) end
  else caps.linux_binder = context:m("rs") end
  local args = pool and {role, tostring(id or pool)} or {role}
  return launch.service(owner, "binder-bench", caps, {"--quiet-startup"}, args, nil,
    function(status) print(role .. " exited " .. tostring(status)) end, env)
end
-- Keep both task handles alive while Ned dispatches exit callbacks.
bench_tasks = {start("server", 101)}
for id = 1, clients do
  bench_tasks[id + 1] = start("client", 101 + id, id - 1)
end
