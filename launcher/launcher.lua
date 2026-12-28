local L4 = require("L4")
local files = dofile("rom/files.lua")
local policy = assert(loadfile("rom/policy.lua"))(files)
local launcher = {files = files, policy = policy}

-- options は Runtime 用、args はゲストの argv[1..]。
function launcher.start(target, caps, options, args, log, env)
  local argv = {}
  for _, value in ipairs(options or {}) do argv[#argv + 1] = value end
  argv[#argv + 1] = "rom/" .. target
  for _, value in ipairs(args or {}) do argv[#argv + 1] = value end
  caps.rom = files.startup(target)
  env = env or {}
  return (env.loader or L4.default_loader):startv({caps = caps, log = log, scheduler = env.scheduler}, "rom/capcomp-runtime", table.unpack(argv))
end

-- spawn と issuer のIPCを主スレッドで処理するため、Zygoteを wait() で待たない。
function launcher.service(owner, target, caps, options, args, log, finished, env)
  local ok, task = pcall(launcher.start, target, caps, options, args, log, env)
  if not ok then
    L4.remove_task(owner)
    error(task)
  end
  task:exit_handler(function(status)
    L4.remove_task(owner)
    if finished then finished(status) end
  end)
  return task
end

return launcher
