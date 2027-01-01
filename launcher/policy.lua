local files = ...
local L4 = require("L4")
local loader = L4.default_loader
local MiB = 1024 * 1024
local policy = {}

function policy.memory(mib)
  return L4.Env.user_factory:create(L4.Proto.Factory, mib * MiB, "allow="):m("rs")
end

-- Moe は allocator の破棄時に配下の Dataspace も破棄する。
-- 送信元の終了後も受信側が読めるよう、チャネル用の枠だけを共有する。
local binder_memory
function policy.guest(mib, modules)
  local caps = {comp_module = files.rom("linux-comp.so"), linux_memory = policy.memory(mib)}
  if L4.Env.rtc then caps.rtc = L4.Env.rtc:m("r") end
  if L4.pool_account then caps.linux_pool = L4.pool_account(caps.linux_memory) end
  for i, name in ipairs(modules or {"android"}) do
    if name == "binder" then
      binder_memory = binder_memory or policy.memory(64)
      caps.binder_memory = binder_memory
    end
    caps["comp_module" .. (i + 1)] = files.rom(name .. "-comp.so")
  end
  return caps
end

-- 実ページを供給する linux_memory と、匿名写像の予約を別々に管理する。
function policy.enable_commit(caps, owner, mib)
  local endpoint = loader:new_channel()
  L4.enable_commit(owner, endpoint, policy.memory(mib))
  caps.linux_commit = endpoint:m("rs")
end

function policy.allow_fork(caps, mib)
  caps.linux_process = policy.memory(mib)
  caps.capcomp_binary = files.rom("capcomp-runtime")
end

function policy.principal(uid, pid, context, groups, hw_manager)
  local endpoint = loader:new_channel()
  local owner = L4.add_task(endpoint, uid, pid, context, groups, hw_manager)
  return endpoint:m("rs"), owner
end

-- 生成元の初期Capabilityを列挙せず、子に必要なものだけを選ぶ。
local function shared(caps)
  return {
    binder_memory = caps.binder_memory and caps.binder_memory:m("rs"),
    linux_binder = caps.linux_binder and caps.linux_binder:m("rs"),
    linux_hwbinder = caps.linux_hwbinder and caps.linux_hwbinder:m("rs"),
    android_log = caps.android_log and caps.android_log:m("r"),
    rtc = caps.rtc and caps.rtc:m("r"),
    linux_archive = caps.linux_archive and caps.linux_archive:m("r"),
    gpu_open = caps.gpu_open and caps.gpu_open:m("r"),
  }
end

-- 固定UIDで生成する場合も、親の管理窓口や再生成権限は渡さない。
function policy.fixed_child(caps, owner, kernel_mib, uid)
  local spawn = loader:new_channel()
  local factory = L4.Env.factory:create(L4.Proto.Factory, kernel_mib * MiB)
  local grants = shared(caps)
  grants.linux_memory = caps.linux_memory:m("rs")
  if caps.linux_commit then grants.linux_commit = caps.linux_commit:m("rs") end
  if caps.linux_files then grants.linux_files = caps.linux_files:m("r") end
  if caps.linux_tmp then grants.linux_tmp = caps.linux_tmp:m("rw") end
  if caps.prop_changed then grants.prop_changed = caps.prop_changed:m("rs") end
  L4.enable_spawn(owner, spawn, factory, uid, nil, grants)
  caps.zygote_spawn = spawn:m("rs")
end

-- Zygoteの初回生成だけがsystem_server。同じUIDの通常アプリには
-- 予約窓口・プロパティ更新・入力の権限を渡さない。
function policy.zygote(caps, owner, kernel_mib, system, apps)
  local spawn, issuer = loader:new_channel(), loader:new_channel()
  local factory = L4.Env.factory:create(L4.Proto.Factory, kernel_mib * MiB)
  L4.enable_spawn(owner, spawn, factory, 0, issuer)
  caps.zygote_spawn = spawn:m("rs")
  -- TIDs are shared only by this Zygote family. Only system_server may
  -- publish cross-process scheduling requests.
  local profiles = L4.Env.user_factory:create(L4.Proto.Dataspace, 256 * 1024 * 1024 + 8192)
  local writer = shared(caps)
  if caps.network then writer.network = caps.network:m("r") end
  if caps.net_sockets then writer.net_sockets = caps.net_sockets:m("rs") end
  if caps.f2fs then writer.f2fs = caps.f2fs:m("rs") end
  if system.boot_complete then writer.boot_complete = system.boot_complete:m("r") end
  writer.profile_writer = profiles:m("rw")
  local webview = loader:create_namespace({})
  local renderer, web_issuer = loader:new_channel(), loader:new_channel()
  L4.enable_spawn(owner, renderer, factory, 0, web_issuer, nil, 1053)
  writer.web_issuer = web_issuer:m("r")
  writer.webview_sockets = webview:m("rs")
  if caps.linux_sockets then writer.linux_sockets = caps.linux_sockets:m("rs") end
  if caps.lmkd_sockets then writer.lmkd_sockets = caps.lmkd_sockets:m("rs") end
  if caps.prop_changed then writer.prop_notify0 = caps.prop_changed:m("r") end
  if system.input then
    writer.input_events = system.input.input_events:m("r")
    writer.touch_irq = system.input.touch_irq:m("rws")
    writer.key_irq = system.input.key_irq:m("rws")
  end
  L4.add_app(owner, 1000, "u:r:system_server:s0", system.mib * MiB,
             system.files, assert(system.properties):m("rw"), writer)
  local reader = shared(caps)
  reader.profile_reader = profiles:m("r")
  if caps.prop_changed then reader.prop_changed = caps.prop_changed:m("rs") end
  -- WebView Zygote の抽象ソケットは通常のアプリや親の制御ソケットと分離する。
  local child = shared(caps)
  policy.allow_fork(child, 512)
  child.zygote_spawn = renderer:m("rs")
  L4.add_app(owner, 0, "u:r:isolated_app:s0", apps[1].mib * MiB, apps[1].files, nil, reader, true)
  child.linux_sockets = webview:m("rws")
  child.profile_reader = profiles:m("r")
  L4.add_app(owner, 1053, "u:r:webview_zygote:s0", system.mib * MiB, apps[1].files, nil, child)
  -- Isolated WebView renderers do not receive network or resolver access.
  if caps.network then reader.network = caps.network:m("r") end
  if caps.net_sockets then reader.net_sockets = caps.net_sockets:m("rs") end
  if caps.network then
    L4.add_app(owner, 1073, "u:r:network_stack:s0", system.mib * MiB, apps[1].files, nil, reader)
  end
  for _, app in ipairs(apps) do
    L4.add_app(owner, app.uid, app.context, app.mib * MiB, app.files, nil, reader)
  end
end

return policy
