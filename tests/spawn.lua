local L4 = require("L4")
local launch = dofile("rom/launcher.lua")
local policy = launch.policy
local marker = launch.files.rom("build.prop")
local function files(name)
  return launch.files.namespace({[name] = marker})
end

local remaining, failed = 2, 0
local function finished(status)
  if status ~= 0 then failed = failed + 1 end
  remaining = remaining - 1
  if remaining == 0 then print("[capcomp-suite] complete cases=2 failed=" .. failed) end
end

local function run(fixed)
  local caps = policy.guest(24)
  policy.allow_fork(caps, 48)
  -- 動的な発行範囲の先頭に固定 PID を置き、両方の親がこの番号を飛ばすことを確認する。
  local gate, owner = policy.principal(0, fixed and 128 or 1, "u:r:zygote:s0")
  caps.launcher = gate
  caps.linux_stdout = L4.Env.log:m("r")
  caps.linux_files = files("parent")
  if fixed then
    policy.fixed_child(caps, owner, 8, 10001)
    launch.service(owner, "launcher-linux", caps, nil, {"fixed"}, nil, finished)
    return
  end
  caps.linux_sockets = L4.default_loader:create_namespace({}):m("rws")
  local properties = L4.Env.user_factory:create(L4.Proto.Dataspace, 128 * 1024)
  caps.prop_writer = properties:m("rw")
  caps.prop_changed = L4.Env.factory:create(L4.Proto.Semaphore):m("rs")
  policy.zygote(caps, owner, 16,
    {mib = 16, files = files("writer"), properties = properties},
    {{uid = 1000, context = "u:r:platform_app:s0", mib = 16, files = files("private")}})
  local options = {"--block-suspend", "--env", "CAPCOMP_SOCKET=stream:zygote"}
  launch.service(owner, "launcher-linux", caps, options, nil, nil, finished)
end

for _, fixed in ipairs({true, false}) do
  local ok, failure = pcall(run, fixed)
  if not ok then
    print(failure)
    finished(1)
  end
end
