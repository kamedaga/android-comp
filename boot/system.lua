local L4 = require("L4")
local launch = dofile("rom/launcher.lua")
local policy = launch.policy
local loader = L4.default_loader
local KiB, MiB = 1024, 1024 * 1024
local services = dofile("rom/services.lua")
local config = {}
do
  local source = L4.Env.rom:query("config.bin")()
  local file = assert(io.open("rom/config.bin", "r"))
  -- 元のファイルごとに切り出し、各Taskには公開対象のDataspaceだけを渡す。
  for line in file:lines() do
    local name, size = line:match("^(%S+) (%d+)$")
    size = assert(tonumber(size))
    local ds = L4.Env.user_factory:create(L4.Proto.Dataspace, size)
    L4.copy_config(ds, source, assert(file:seek()), size)
    config[name] = {file = ds:m("r"), value = assert(file:read(size))}
  end
  file:close()
end

local function rom_file(name)
  if config[name] then return config[name].file end
  return L4.Env.rom:query(name)():m("r")
end

-- 空の公開ディレクトリには書込み口がないので、同じ空のNamespaceを使える。
local empty_namespace
local function read_only_namespace(files)
  if not next(files) then
    empty_namespace = empty_namespace or L4.default_loader:create_namespace({}):m("r")
    return empty_namespace
  end
  return L4.default_loader:create_namespace(files):m("r")
end

local properties = L4.Env.user_factory:create(L4.Proto.Dataspace, 128 * KiB)
local changes = {}
local function reader()
  local sem = L4.Env.factory:create(L4.Proto.Semaphore)
  changes[#changes + 1] = sem
  return sem:m("rs")
end
for _, service in ipairs(services) do
  if service.name ~= "sm" then service.changed = reader() end
end
local network_changed = reader()
local gate_ready = L4.Env.factory:create(L4.Proto.Semaphore)
local binder, hardware = loader:new_channel(), loader:new_channel()
local lmkd = loader:create_namespace({})
local tasks = {}
local publish = assert(loadfile("rom/system-files.lua"))
local files = publish(services, properties, rom_file, read_only_namespace)

local function configure_zygote(service, caps, owner)
  -- app_process が所有者とモードを設定する dalvik-cache は Zygote 専用。
  caps.linux_dirs = L4.Env.user_factory:create(L4.Proto.Dataspace, 64 * KiB):m("rw")
  caps.linux_sockets = loader:create_namespace({}):m("rws")
  caps.lmkd_sockets = lmkd:m("rs")
  caps.gpu_open = L4.Env.gpu_open:m("r")
  caps.linux_archive = rom_file("framework.tar")
  local function child(label, writer)
    local profile = {label = label, writer = writer, dirs = not writer and "app.dirs"}
    return files(setmetatable(profile, {__index = service}), true)
  end
  local apps = {}
  for _, label in ipairs({"sm-app", "sm-platform", "sm-priv"}) do
    apps[#apps + 1] = {uid = 0, context = config[label].value, mib = 1024, files = child(label, false)}
  end
  policy.zygote(caps, owner, 128, {mib = 1024, files = child("sm-system", true),
                                   properties = properties, input = L4.Env}, apps)
end

local function capabilities(service, owner, caps)
  local name = service.name
  caps.linux_files = files(service)
  caps.linux_stdout = L4.Env.user_factory:create(L4.Proto.Log, name .. "-out", "green"):m("r")
  caps.android_log = caps.linux_stdout
  policy.allow_fork(caps, service.process)
  if service.archive then caps.linux_archive = rom_file(service.archive) end
  if service.dirs then
    local size = name == "vold" and (4096 + 8 * 64 * KiB) or 4096
    caps.linux_tmp = L4.Env.user_factory:create(L4.Proto.Dataspace, size):m("rw")
    if name == "vold" then caps.linux_dirs = L4.Env.user_factory:create(L4.Proto.Dataspace, 64 * KiB):m("rw") end
  end
  if name == "sm" then
    caps.linux_archive = rom_file("display-vintf.tar")
    caps.prop_writer = properties:m("rw")
    for i, sem in ipairs(changes) do caps["prop_notify" .. (i - 1)] = sem:m("r") end
    caps.linux_kmsg = caps.linux_stdout
    caps.binder_mgr = binder:m("rwsc")
    return
  end
  caps.prop_changed = service.changed
  if name ~= "lmkd" then caps.linux_binder = binder:m("rs") end
  if name == "hwsm" or name == "vold" then caps.prop_update = properties:m("rw") end
  if name == "hwsm" then
    caps.hwbinder_mgr = hardware:m("rwsc")
    caps.linux_kmsg = caps.linux_stdout
  elseif name == "audio" or name == "audiohal" then
    caps.linux_hwbinder = hardware:m("rs")
  elseif name == "apexd" then
    caps.linux_kmsg = caps.linux_stdout
  elseif name == "sf" then
    caps.linux_drm = L4.Env.linux_drm:m("r")
    caps.gpu_buffers = L4.Env.gpu_buffers:m("rw")
  elseif name == "hwc" then
    caps.linux_scanout = L4.Env.linux_scanout:m("r")
  elseif name == "gralloc" then
    caps.linux_drm_alloc = L4.Env.linux_drm_alloc:m("r")
  elseif name == "lmkd" then
    caps.linux_sockets = lmkd:m("rws")
  elseif service.zygote then
    configure_zygote(service, caps, owner)
  end
  if service.signal_ready then caps.binder_ready = gate_ready:m("r") end
  if service.wait_ready then caps.wait_for_service = gate_ready:m("rs") end
end

local function arguments(service)
  local dir = "/system/bin/"
  if service.hw then dir = "/system/bin/hw/" end
  if service.vendor then dir = "/vendor/bin/hw/" end
  if service.hal then dir = "/apex/com.android.hardware." .. service.hal .. "/bin/hw/" end
  local opts = {config["full-log"] and "--quiet-startup" or "--compact-log", "--guest-path", dir .. service.target}
  local function add(...)
    for _, value in ipairs({...}) do opts[#opts+1] = value end
  end
  if not service.dirs then add("--immutable-files") end
  if service.zygote or service.dirs then add("--env", "ANDROID_DATA=/data", "--env", "ANDROID_ROOT=/system") end
  if service.seqpacket then add("--seqpacket-socket", service.seqpacket) end
  if not service.zygote then return opts, service.args end

  local function classpath(name)
    return config[name .. ".classpath"].value:match("([^\n]+)\n?([^\n]*)")
  end
  local boot, dex = classpath("framework")
  local server, standalone = classpath("systemserver")
  add("--guest-gs", "--ibtpoline", "--jit-cache", "--stack-size", "2097152", "--load-min", "0x30000000",
      "--env", "ANDROID_ART_ROOT=/apex/com.android.art", "--env", "ANDROID_I18N_ROOT=/apex/com.android.i18n",
      "--env", "ANDROID_TZDATA_ROOT=/apex/com.android.tzdata", "--env", "SYSTEMSERVERCLASSPATH=" .. server,
      "--block-suspend", "--zygote-sockets", "--env", "BOOTCLASSPATH=" .. boot, "--env", "DEX2OATBOOTCLASSPATH=" .. dex)
  if standalone and standalone ~= "" then add("--env", "STANDALONE_SYSTEMSERVER_JARS=" .. standalone) end
  return opts, {"-Xzygote", "-Xbootclasspath:" .. boot, "-Xnoimage-dex2oat", "/system/bin",
                "--zygote", "--start-system-server", "--socket-name=zygote"}
end

local function start(service)
  local name = service.name
  local memory = policy.memory(service.zygote and 128 or 32)
  local factory = L4.Env.factory:create(L4.Proto.Factory, (service.zygote and 64 or 8) * MiB):m("rws")
  local env = {
    loader = L4.Loader.new({mem = memory, rm_fab = memory, factory = factory, default_caps = {}}),
    scheduler = loader:create_sched_proxy({prio_limit = 2, prio_offset = 0, cpus = L4.Cpu_set:new()}):m("rs"),
  }
  local caps = policy.guest(service.memory, {"android", "binder"})
  local owner
  caps.launcher, owner = policy.principal(service.uid or 1000, service.pid, config[service.label].value, false, name == "hwsm")
  capabilities(service, owner, caps)
  local opts, args = arguments(service)
  local log = L4.Env.user_factory:create(L4.Proto.Log, name, "yellow"):m("r")
  tasks[name] = launch.service(owner, service.target, caps, opts, args, log, function(status)
    print("[android] " .. name .. " exited " .. tostring(status))
  end, env)
end

for _, service in ipairs(services) do
  start(service)
  if service.name == "sm" then
    local network = loader:new_channel()
    local task, _, _, _, daemon, stats = assert(loadfile("rom/android-network.lua"))(
        network, {properties = properties, binder = binder, changed = network_changed})
    tasks.network, tasks.netd = task, daemon
    files = publish(services, properties, rom_file, read_only_namespace, stats)
  end
end
