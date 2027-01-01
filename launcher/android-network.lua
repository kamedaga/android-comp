local network, android = ...
local L4 = require("L4")
local loader = L4.default_loader
local launch = dofile("rom/launcher.lua")
local policy = launch.policy
local rom, ns = launch.files.rom, launch.files.namespace
-- BPF_MAP_CREATEの名前は15文字まで。pin名は元のシンボル名を使う。
local maps = {}
for name in io.lines("rom/netd.maps") do maps[#maps + 1] = name end
local service = {launcher = policy.principal(1051, 80, "u:r:netd:s0"), network = network:m("rwsc")}
if L4.Env.net_bus then service.vbus = L4.Env.net_bus end
local registry = loader:new_channel()
service.pins = registry:m("rwsc")
local pins, definitions, stats, clat = {}, {}, {}, {}
-- service-connectivity.jarが開くMapを列挙し、新しいMapを自動で公開しない。
local connectivity = {
  app_uid_stats_map = true, blocked_ports_map = true, configuration_map = true,
  cookie_tag_map = true, data_saver_enabled_map = true, iface_index_name_map = true,
  iface_stats_map = true, ingress_discard_map = true, local_net_access_map = true,
  local_net_blocked_uid_map = true, stats_map_A = true, stats_map_B = true,
  uid_counterset_map = true, uid_owner_map = true, uid_permission_map = true,
}
local permissions, ports
for i, name in ipairs(maps) do
  local gate = loader:new_channel()
  if name == "uid_permission_map" then permissions = gate end
  if name == "blocked_ports_map" then ports = gate end
  service["map" .. i] = gate:m("rwsc")
  definitions[name:sub(1, 15)] = gate:m("rw")
  if name:match("^clat_") then
    clat["map_clatd_" .. name] = gate:m("rw")
  else
    pins["map_netd_" .. name] = gate:m("rw")
  end
  if (android and connectivity[name]) or name == "app_uid_stats_map" then
    stats["map_netd_" .. name] = gate:m("rw")
  end
end
local scheduler = android and android.scheduler
local server = loader:startv({caps = service, scheduler = scheduler and scheduler:m("rs")}, "rom/android-network", table.unpack(maps))
local bpffs = ns({netd_shared = pins, netd_readonly = {}, net_private = {}, net_shared = clat,
                  tethering = {}, memevents = {}, vendor = {}, loader = {}})
local function start(name, pid)
  local shared = android and name == "netd" and android.properties
  local props = shared or L4.Env.user_factory:create(L4.Proto.Dataspace, 128 * 1024)
  local log = L4.Env.user_factory:create(L4.Proto.Log, name, "green"):m("r")
  local endpoint, owner = policy.principal(0, pid, "u:r:" .. name .. ":s0", name == "netd")
  local caps = policy.guest(shared and 128 or 64, shared and {"android", "binder"} or nil)
  caps.launcher, caps.network = endpoint, network:m("r")
  caps.bpffs, caps.bpf_programs = bpffs, network:m("r")
  caps.linux_files, caps.linux_archive = launch.files.network(name, props), rom(name .. ".tar")
  caps.linux_stdout, caps.android_log, caps.linux_kmsg = log, log, log
  if not shared then caps.prop_writer = props:m("rw") end
  if name == "netbpfload" then
    caps.bpf_loader = ns(definitions)
    caps.pins = registry:m("rw")
  else
    if shared then
      caps.linux_binder = android.binder:m("rs")
      caps.prop_changed = android.changed:m("rs")
    end
    caps.linux_sockets = (shared and android.sockets or loader:create_namespace({})):m("rws")
    caps.xtables = L4.Env.user_factory:create(L4.Proto.Dataspace, 1024 * 1024):m("rw")
    caps.linux_tmp = L4.Env.user_factory:create(L4.Proto.Dataspace, 4096 + 8 * 65536):m("rw")
    caps.pins = registry:m("r")
    caps.linux_net_admin = caps.xtables
    policy.allow_fork(caps, 64)
  end
  local dir = name == "netbpfload" and "/apex/com.android.tethering/bin/" or "/system/bin/"
  local args = {"--guest-path", dir .. name, "--env", "ANDROID_ROOT=/system"}
  if android then table.insert(args, android.log) end
  if name == "netd" then
    table.insert(args, "--netd-sockets")
  else
    table.insert(args, "--kmsg")
  end
  return launch.service(owner, name, caps, args, nil, log, function(status)
    print("network: " .. name .. " exited with " .. tostring(status))
  end, {scheduler = scheduler and scheduler:m("rs")})
end

-- Mapをpinしてからnetdを起動する。常駐するnetdの終了は起動側で待たない。
local status = start("netbpfload", 81):wait()
assert(status == 0, "Android BPF loader failed")
local daemon = start("netd", 82)
return server, permissions, registry, ports, daemon, ns({netd_shared = stats, net_shared = clat, registry = registry:m("r")})
