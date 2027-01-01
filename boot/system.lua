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
    local entry = {file = ds:m("r")}
    if name:match("%.tar$") or name == "art_exec" or name == "dex2oat64" or name == "profman" then
      assert(file:seek("cur", size))
    else
      entry.value = assert(file:read(size))
    end
    config[name] = entry
  end
  file:close()
end

local function rom_file(name)
  if name == "build.prop" and config["art-build.prop"] then return config["art-build.prop"].file end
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

local boot_complete
if config.dexopt then
  local mode = config.dexopt.value
  local args = mode == "background" and {"package", "bg-dexopt-job"}
               or {"package", "compile", "-m", "speed", mode}
  boot_complete = L4.Env.factory:create(L4.Proto.Semaphore)
  services[#services + 1] = {name = "dexopt", pid = 68, uid = 2000, label = "sm-shell", target = "cmd",
                            archive = "framework.tar", process = 8, memory = 128, args = args}
end
-- ART APEX の init.rc は artd を disabled / interface aidl artd として登録する。
local start_artd
if config["sm-artd"] then
  start_artd = L4.Env.factory:create(L4.Proto.Semaphore)
  -- 初回の並列数は modules.pl で指定する。dex2oat の子も同じメモリ割当枠を使う。
  services[#services + 1] = {name = "artd", pid = 69, uid = 0, label = "sm-artd", target = "artd",
                            dirs = "data.dirs", archive = "framework.tar", process = 256, memory = 4096}
end
local properties = L4.Env.user_factory:create(L4.Proto.Dataspace, 128 * KiB)
local changes = {}
local function reader()
  local sem = L4.Env.factory:create(L4.Proto.Semaphore)
  changes[#changes + 1] = sem
  return sem:m("rs")
end
-- 最初の Binder ループへの参加通知は一度だけ。未定義の依存先や循環を起動前に検出する。
local providers = {}
for _, service in ipairs(services) do
  if service.name ~= "sm" then service.changed = reader() end
  if service.wait_for then
    local provider = assert(providers[service.wait_for], "Expected earlier service " .. service.wait_for)
    assert(not provider.ready, "Duplicate Binder waiter for " .. provider.name)
    provider.ready = L4.Env.factory:create(L4.Proto.Semaphore)
    service.wait_ready = provider.ready
  end
  providers[service.name] = service
end
local network_changed = reader()
local network = loader:new_channel()
local net_sockets = loader:create_namespace({})
local binder, hardware = loader:new_channel(), loader:new_channel()
local lmkd = loader:create_namespace({})
local tasks = {}
local publish = assert(loadfile("rom/system-files.lua"))
local files = publish(services, properties, rom_file, read_only_namespace, config["apex.list"].value)

local function configure_zygote(service, caps, owner)
  -- app_process が所有者とモードを設定する dalvik-cache は Zygote 専用。
  caps.linux_dirs = L4.Env.user_factory:create(L4.Proto.Dataspace, 64 * KiB):m("rw")
  caps.linux_sockets = loader:create_namespace({}):m("rws")
  caps.lmkd_sockets = lmkd:m("rs")
  caps.network = network:m("r")
  caps.net_sockets = net_sockets:m("rs")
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
                                   properties = properties, input = L4.Env,
                                   boot_complete = boot_complete}, apps)
end

local function capabilities(service, owner, caps)
  local name = service.name
  caps.linux_files = files(service)
  if L4.Env.f2fs and (service.zygote or service.dirs) then caps.f2fs = L4.Env.f2fs:m("rs") end
  caps.linux_stdout = L4.Env.user_factory:create(L4.Proto.Log, name .. "-out", "green"):m("r")
  caps.android_log = caps.linux_stdout
  policy.allow_fork(caps, service.process)
  if service.archive then caps.linux_archive = rom_file(service.archive) end
  if service.dirs and name ~= "artd" then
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
    if start_artd then caps.start_artd = start_artd:m("r") end
    return
  end
  if name == "artd" then
    caps.wait_for_service = start_artd:m("rs")
  elseif name == "dexopt" then
    caps.wait_for_boot = boot_complete:m("rs")
    caps.linux_stdin = L4.Env.user_factory:create(L4.Proto.Log, "cmd-in", "green"):m("rs")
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
  elseif name == "camhal" then
    caps.gpu_open = L4.Env.gpu_open:m("r")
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
  if service.ready then caps.binder_ready = service.ready:m("r") end
  if service.wait_ready then caps.wait_for_service = service.wait_ready:m("rs") end
end

local log_option = config["full-log"] and "--quiet-startup" or config["compact-log"] and "--compact-log" or "--boot-log"

local function arguments(service)
  local dir = "/system/bin/"
  if service.name == "artd" then dir = "/apex/com.android.art/bin/" end
  if service.hw then dir = "/system/bin/hw/" end
  if service.vendor then dir = "/vendor/bin/hw/" end
  if service.hal then dir = "/apex/com.android.hardware." .. service.hal .. "/bin/hw/" end
  local opts = {log_option, "--guest-path", dir .. service.target}
  local function add(...)
    for _, value in ipairs({...}) do opts[#opts+1] = value end
  end
  if service.sys_nice then add("--sys-nice") end
  if service.priority then add("--priority", tostring(service.priority)) end
  for _, profile in ipairs(service.task_profiles or {}) do add("--task-profile", profile) end
  if not service.dirs or service.name == "artd" then add("--immutable-files") end
  if service.zygote or service.dirs then add("--env", "ANDROID_DATA=/data", "--env", "ANDROID_ROOT=/system") end
  if service.seqpacket then add("--seqpacket-socket", service.seqpacket) end
  if not service.zygote and service.name ~= "artd" then return opts, service.args end

  local function classpath(name)
    return config[name .. ".classpath"].value:match("([^\n]+)\n?([^\n]*)")
  end
  local boot, dex = classpath("framework")
  local server, standalone = classpath("systemserver")
  -- Settings などの大きな APK を開き直すたびに展開しない。上限は子プロセスごとに適用する。
  add("--file-cache-mib", "256", "--guest-gs", "--ibtpoline", "--jit-cache", "--stack-size", "2097152", "--load-min", "0x30000000",
      "--env", "ANDROID_STORAGE=/storage", "--env", "EXTERNAL_STORAGE=/sdcard",
      "--env", "ANDROID_ART_ROOT=/apex/com.android.art", "--env", "ANDROID_I18N_ROOT=/apex/com.android.i18n",
      "--env", "ANDROID_TZDATA_ROOT=/apex/com.android.tzdata", "--env", "SYSTEMSERVERCLASSPATH=" .. server,
      "--env", "BOOTCLASSPATH=" .. boot, "--env", "DEX2OATBOOTCLASSPATH=" .. dex)
  if standalone and standalone ~= "" then add("--env", "STANDALONE_SYSTEMSERVER_JARS=" .. standalone) end
  if service.name == "artd" then return opts, service.args end
  add("--block-suspend", "--zygote-sockets")
  local args = {"-Xzygote", "-Xbootclasspath:" .. boot}
  if config["art-image"] then
    -- ART の既定の再配置先はゲストの低位 mmap 領域外。生成時の配置を使う。
    table.insert(args, "-Xnorelocate")
    if config["sm-artd"] then
      -- 事前コンパイル済みのクラスも採取し、JIT 通知の少ないアプリでも保存する。
      table.insert(args, "-Xps-profile-aot-code")
      table.insert(args, "-Xps-save-without-jit-notifications")
      table.insert(args, "-Xps-min-classes-to-save:1")
      table.insert(args, "-Xps-min-methods-to-save:1")
      table.insert(args, "-Xps-min-first-save-ms:6000")
      table.insert(args, "-Xps-min-save-period-ms:10000")
    else
      table.insert(args, "-Ximage:/system/framework/boot.art")
    end
  else
    table.insert(args, "-Xnoimage-dex2oat")
  end
  for _, arg in ipairs({"/system/bin", "--zygote", "--start-system-server", "--socket-name=zygote"}) do
    table.insert(args, arg)
  end
  return opts, args
end

local function start(service)
  local name = service.name
  local memory = policy.memory(service.zygote and 128 or 32)
  local factory = L4.Env.factory:create(L4.Proto.Factory, (service.zygote and 64 or 8) * MiB):m("rws")
  local env = {
    loader = L4.Loader.new({mem = memory, rm_fab = memory, factory = factory, default_caps = {}}),
    scheduler = L4.Env.scheduler:m("rs"),
  }
  local caps = policy.guest(service.memory, {"android", "binder"})
  local owner
  caps.launcher, owner = policy.principal(service.uid or 1000, service.pid, config[service.label].value, false, name == "hwsm")
  policy.enable_commit(caps, owner, service.memory)
  capabilities(service, owner, caps)
  local opts, args = arguments(service)
  local log = L4.Env.user_factory:create(L4.Proto.Log, name, "yellow"):m("r")
  tasks[name] = launch.service(owner, service.target, caps, opts, args, log, function(status)
    print("[android] " .. name .. " exited " .. tostring(status))
  end, env)
end

for _, service in ipairs(services) do
  -- init.rc の bpf-progs-loaded → netd → zygote-start の順に合わせる。
  if service.zygote then
    local task, _, _, _, daemon, stats = assert(loadfile("rom/android-network.lua"))(
        network, {scheduler = L4.Env.scheduler, properties = properties, binder = binder,
                  changed = network_changed, sockets = net_sockets, log = log_option})
    tasks.network, tasks.netd = task, daemon
    files = publish(services, properties, rom_file, read_only_namespace, config["apex.list"].value, stats)
  end
  start(service)
end
