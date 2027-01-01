local function run()
  local L4 = require("L4")
  local loader = L4.default_loader
  local launch = dofile("rom/launcher.lua")
  local policy = launch.policy
  local principal = policy.principal
  local network = loader:new_channel()

  local android = arg[1] == "android"
  local service, permissions, registry, ports, daemon, stats
  if android then
    service, permissions, registry, ports, daemon, stats = assert(loadfile("rom/android-network.lua"))(network)
  else
    local issuer = principal(1051, 1, "u:r:netd:s0")
    permissions = loader:new_channel()
    local service_caps = {launcher = issuer, network = network:m("rwsc"), map1 = permissions:m("rwsc")}
    service = loader:startv({caps = service_caps}, "rom/android-network", "--self-test", "uid_permission_map")

    -- UIDを固定し、管理権限を付与した発行窓口だけで別Taskを移動できることを確認する。
    for _, mode in ipairs({"ordinary", "manage", "cleanup"}) do
      local endpoint, client = principal(1000, 20, "u:r:system_server:s0", mode ~= "ordinary")
      local caps = policy.guest(8)
      caps.launcher = endpoint
      local status = launch.start("cgroup-linux", caps, nil, {mode}):wait()
      L4.remove_task(client)
      assert(status == 0, mode .. " cgroup check failed at line " .. tostring(status))
      print("netd: cgroup " .. mode .. " verified")
    end

  end

  local function manage(mode, rights)
    local endpoint, owner = principal(1000, 21, "u:r:system_server:s0", rights == "rw" and (not android or mode == "android"))
    local caps = policy.guest(8)
    caps.launcher = endpoint
    if not android and rights == "rw" then caps.bpf_programs = network:m("r") end
    if mode == "vfs" then
      local bpf = {netd_shared = {}, net_shared = {}}
      caps.linux_files = loader:create_namespace({apex = {["com.android.tethering"] = {etc = {bpf = bpf}}}}):m("r")
      caps.bpf_loader = loader:create_namespace({}):m("r")
    end
    if mode == "reader" then
      policy.allow_fork(caps, 16)
    end
    if registry then caps.pins = registry:m("r") end
    if rights then
      local pins = {map_netd_uid_permission_map = permissions:m(rights)}
      if mode == "android" then pins.map_netd_blocked_ports_map = ports:m("rw") end
      caps.bpffs = loader:create_namespace({netd_shared = pins}):m("r")
    end
    if mode == "traffic" then caps.bpffs = stats:m("r") end
    local status = launch.start("map-linux", caps, nil, {mode}):wait()
    L4.remove_task(owner)
    assert(status == 0, mode .. " BPF check failed at line " .. tostring(status))
    print("netd: bpffs " .. mode .. " verified")
  end

  manage("vfs")
  manage("hidden")
  manage(android and "android" or "init", "rw")
  manage("reader", "r")

  -- 同じ実行ファイルと同じ引数で起動し、UIDはLauncherの登録情報だけで変える。
  local cases = {{10123, 0}, {10124, 1}, {10125, 1}, {110123, 0}, {110124, 1}, {10123, 1}}
  for i, case in ipairs(cases) do
    if i == #cases then manage("update", "rw") end
    local endpoint, client = principal(case[1], i + 1, "u:r:untrusted_app:s0")
    local caps = {launcher = endpoint, network = network:m("r")}
    local native = loader:startv({caps = caps}, "rom/android-net-client"):wait()
    assert(native == 10 + case[2], "Unexpected policy result: " .. tostring(native))
    L4.remove_task(client)

    local guest, id = principal(case[1], i + 10, "u:r:untrusted_app:s0")
    local client_caps = policy.guest(8)
    client_caps.linux_process = policy.memory(8) -- TCP受信スレッド用
    client_caps.launcher, client_caps.network = guest, network:m("r")
    local status = launch.start("socket-linux", client_caps, nil, android and {"blocked-port"} or {}):wait()
    L4.remove_task(id)
    assert(status == native, "Unexpected Linux socket result: " .. tostring(status))
  end
  if android then
    local function test(name, uid, args)
      local guest, id = principal(uid, 120, uid == 0 and "u:r:netd:s0" or "u:r:untrusted_app:s0")
      local caps = policy.guest(16)
      caps.launcher, caps.network = guest, network:m("r")
      local status = launch.start(name, caps, nil, args):wait()
      L4.remove_task(id)
      assert(status == 0, name .. " failed at line " .. tostring(status))
    end
    test("route-linux", 10123, {"denied"})
    test("route-linux", 0, {})
    test("external-linux", 10123, {assert(io.lines("rom/echo.port")())})
    manage("traffic")
    print("PASS: guest rtnetlink, UID isolation and virtio-net UDP/TCP")
  end
  if daemon then assert(daemon:state() == "running") end
  assert(service:state() == "running")
  print(android and "PASS: Android BPF loader, netd hooks and Netstack3 loopback" or "PASS: netd.o on L4Re")
end

local ok, reason = pcall(run)
if not ok then print("Network test failed: " .. tostring(reason)) end
print("[capcomp-suite] complete cases=1 failed=" .. (ok and "0" or "1"))
