local services, properties, rom_file, read_only_namespace, apex_list, stats = ...

-- 公開内容が同じ読取り専用の部分だけを共有し、Moeの管理用slotの消費を抑える。
local bionic, runtime_apex
local linkerconfig, property_files, base_apex, empty_vendor
local labels = {}
local function attributes(label)
  if not labels[label] then
    local attr = read_only_namespace({current = rom_file(label)})
    labels[label] = read_only_namespace({attr = attr})
  end
  return labels[label]
end

return function(service, child)
  local libraries = {
    ["libc.so"] = rom_file("libc.so"),
    ["libm.so"] = rom_file("libm.so"),
    ["libdl.so"] = rom_file("libdl.so"),
    ["libdl_android.so"] = rom_file("libdl_android.so"),
    ["ld-android.so"] = rom_file("linker64"),
  }
  bionic = bionic or read_only_namespace(libraries)
  -- Zygoteの子がHWUIを初期化する時点でMesaとデバイス情報を解決する。
  local render = service.name == "sf" or service.name == "camhal" or (service.zygote and child)
  if render or service.name == "gralloc" then
    libraries["libdrm.so"] = rom_file("libdrm.so")
  end
  if service.name == "hwc" or service.name == "camera" then libraries["mapper.virtio.so"] = rom_file("mapper.virtio.so") end
  if render then
    for _, name in ipairs({"libEGL_mesa.so", "libGLESv2_mesa.so", "libgallium_dri.so", "mapper.virtio.so"}) do
      libraries[name] = rom_file(name)
    end
  end
  local files = {}
  if service.dirs then files["data.dirs"] = rom_file(service.dirs) end
  for _, name in ipairs({"libbinder.so", "libbinder_ndk.so", "libbase.so", "libutils.so", "libcutils.so",
                         "libvndksupport.so", "libapexsupport.so", "liblog.so", "libc++.so"}) do
    libraries[name] = rom_file(name)
  end
  files.etc = read_only_namespace({["task_profiles.json"] = rom_file("task_profiles.json"),
                                   ["cgroups.json"] = rom_file("cgroups.json")})
  local binaries = {linker64 = rom_file("linker64")}
  if service.target == "servicemanager" or service.name == "hwsm" or service.target == "apexd" then
    for _, name in ipairs({"libvintf.so", "libtinyxml2.so", "libperfetto_c.so", "libselinux.so",
                           "libpcre2.so", "libpackagelistparser.so", "libz.so"}) do
      libraries[name] = rom_file(name)
    end
    binaries.bootstrap = read_only_namespace({linker64 = rom_file("bootstrap-linker64")})
    libraries.bootstrap = bionic
  end
  if service.hw then
    binaries.hw = read_only_namespace({[service.target] = rom_file(service.target)})
  elseif not service.hal and not service.vendor and service.name ~= "artd" then
    binaries[service.target] = rom_file(service.target)
  end
  if service.name == "audio" or service.name == "audiohal" then
    binaries.hwservicemanager = rom_file("hwservicemanager")
  end
  local bin = read_only_namespace(binaries)
  local system = {bin = bin, lib64 = read_only_namespace(libraries), etc = files.etc}
  local sys = {}
  if render or service.name == "hwc" then
    local pci = read_only_namespace({vendor = rom_file("pci-vendor"), device = rom_file("pci-device"),
      subsystem_vendor = rom_file("pci-vendor"), subsystem_device = rom_file("pci-device"),
      revision = rom_file("pci-revision"), uevent = rom_file("pci-event")})
    local nodes = read_only_namespace({["226:0"] = read_only_namespace({device = pci, uevent = rom_file("card-event")}),
      ["226:128"] = read_only_namespace({device = pci, uevent = rom_file("render-event")})})
    sys.dev = read_only_namespace({char = nodes})
  end
  if (service.target == "apexd" or service.zygote) then
    local packages = {}
    for name in apex_list:gmatch("[^\r\n]+") do
      packages["com.android." .. name] = rom_file(name)
    end
    system.apex = read_only_namespace(packages)
  end
  if service.zygote or service.name == "artd" then
    if service.zygote and not child then files["data.dirs"] = rom_file("zygote.dirs") end
    local etc = {["task_profiles.json"] = rom_file("task_profiles.json"), ["cgroups.json"] = rom_file("cgroups.json"),
                 ["public.libraries.txt"] = rom_file("public.libraries.txt")}
    etc["preloaded-classes"] = rom_file("preloaded-classes")
    system.etc = read_only_namespace(etc)
    local framework = {}
    framework["framework-res.apk"] = rom_file("framework-res.apk")
    -- Zygoteと子Taskで同じROMを参照し、各アプリの枠で再展開しない。
    framework["framework.jar"] = rom_file("framework.jar")
    -- ARTがシステム由来のDEXを判別する際に各パーティションのrootを参照する。
    for _, root in ipairs({"system_ext", "product", "odm", "oem"}) do
      files[root] = read_only_namespace({})
    end
    if service.writer then
      if stats then
        sys.fs = read_only_namespace({bpf = stats})
      end
      -- 書込み可能なディレクトリの初期構成はsystem_serverだけに渡す。
      files["data.dirs"] = rom_file("data.dirs")
    end
    if child then
      -- Zygoteの子はUID切替え前にユーザー0の空の外部ストレージをbindする。
      files.mnt = read_only_namespace({
        expand = read_only_namespace({}),
        user = read_only_namespace({["0"] = read_only_namespace({})}),
        installer = read_only_namespace({["0"] = read_only_namespace({})}),
        pass_through = read_only_namespace({["0"] = read_only_namespace({})}),
      })
      files.storage = read_only_namespace({})
    end
    system.framework = read_only_namespace(framework)
  end
  local own = attributes(service.label)
  local proc = {["thread-self"] = own, ["1"] = own, self = own}
  if service.pid then proc[tostring(service.pid)] = own end
  if service.name == "sm" or service.name == "hwsm" then
    for _, caller in ipairs(services) do
      if caller ~= service and caller.label then proc[tostring(caller.pid)] = attributes(caller.label) end
    end
  end
  files.proc = read_only_namespace(proc)
  if service.target == "servicemanager" or service.name == "hwsm" then
    local hardware = service.name == "hwsm"
    system["build.prop"] = rom_file("build.prop")
    local etc = {selinux = read_only_namespace({
      plat_service_contexts = rom_file("plat_service_contexts"),
    })}
    etc.vintf = read_only_namespace({manifest = read_only_namespace({})})
    system.etc = read_only_namespace(etc)
    local class = read_only_namespace({
      index = rom_file(hardware and "sm-two" or "sm-one"),
      perms = read_only_namespace({add = rom_file("sm-one"), find = rom_file("sm-two"), list = rom_file("sm-three")}),
    })
    sys.fs = read_only_namespace({selinux = read_only_namespace({
      status = rom_file("sm-status"), enforce = rom_file("sm-one"), deny_unknown = rom_file("sm-one"),
      class = read_only_namespace({[hardware and "hwservice_manager" or "service_manager"] = class}), access = rom_file("sm-access"),
    })})
  end
  if next(sys) then files.sys = read_only_namespace(sys) end
  if properties then
    -- EventHubが監視するinputを含む場合だけ、専用の/devを作る。
    if service.writer then
      files.dev = read_only_namespace({__properties__ = properties:m("r"), input = read_only_namespace({})})
    else
      property_files = property_files or read_only_namespace({__properties__ = properties:m("r")})
      files.dev = property_files
    end
  end
  linkerconfig = linkerconfig or read_only_namespace({["ld.config.txt"] = rom_file("android-ld.config.txt")})
  files.linkerconfig = linkerconfig
  files.system = read_only_namespace(system)
  -- vendorの探索先はsystemと分離する。明示的に渡したライブラリだけを公開する。
  local vendor = {}
  if (service.name == "sm" or service.name == "hwsm") then
    vendor.etc = read_only_namespace({vintf = read_only_namespace({manifest = read_only_namespace({})})})
  end
  if render then
    vendor.lib64 = read_only_namespace({egl = read_only_namespace({
      ["libEGL_mesa.so"] = libraries["libEGL_mesa.so"],
      ["libGLESv2_mesa.so"] = libraries["libGLESv2_mesa.so"]})})
  end
  if service.vendor then
    vendor.bin = read_only_namespace({hw = read_only_namespace({[service.target] = rom_file(service.target)})})
  end
  if not next(vendor) then
    empty_vendor = empty_vendor or read_only_namespace({lib64 = read_only_namespace({}), bin = read_only_namespace({})})
    files.vendor = empty_vendor
  else
    vendor.lib64 = vendor.lib64 or read_only_namespace({})
    vendor.bin = vendor.bin or read_only_namespace({})
    files.vendor = read_only_namespace(vendor)
  end
  if not runtime_apex then
    runtime_apex = read_only_namespace({
      bin = read_only_namespace({linker64 = rom_file("linker64")}),
      lib64 = read_only_namespace({bionic = bionic, ["ld-android.so"] = rom_file("linker64")}),
    })
  end
  local apex = {}
  local function etc(name, files)
    return read_only_namespace({etc = read_only_namespace({[name] = read_only_namespace(files)})})
  end
  if service.zygote or service.name == "artd" then
    -- ARTはJARを開く前にAPEXとキャッシュの親ディレクトリを検査する。
    local art = {javalib = read_only_namespace({}), lib64 = read_only_namespace({})}
    if service.name == "artd" then
      files.mnt = read_only_namespace({expand = read_only_namespace({})})
      local tools = {}
      for _, name in ipairs({"artd", "art_exec", "dex2oat64", "profman"}) do tools[name] = rom_file(name) end
      art.bin = read_only_namespace(tools)
    end
    apex["com.android.art"] = read_only_namespace(art)
    local data = {["dalvik-cache"] = read_only_namespace({x86_64 = read_only_namespace({})})}
    -- V8 は W+X の CodeRange を要求するため、書込みと実行を分ける環境ではインタプリタを使う。
    if child and not service.writer then
      data["local"] = read_only_namespace({tmp = read_only_namespace({
        ["webview-command-line"] = rom_file("webview-command-line")})})
    end
    files.data = read_only_namespace(data)
    apex["com.android.i18n"] = etc("icu", {["icudt76l.dat"] = rom_file("icudt76l.dat")})
    local zones = {}
    for _, name in ipairs({"metaZones.res", "timezoneTypes.res", "windowsZones.res", "zoneinfo64.res"}) do
      zones[name] = rom_file(name)
    end
    apex["com.android.tzdata"] = etc("tz", {
      tzdata = rom_file("tzdata"), tz_version = rom_file("tz_version"),
      versioned = read_only_namespace({["9"] = read_only_namespace({
        tzdata = rom_file("tzdata"), tz_version = rom_file("tz_version"),
        icu = read_only_namespace(zones),
      })}),
    })
  elseif service.target == "mediametrics" then
    -- AudioAnalyticsの時刻変換にはBionic用のtzdataだけを公開する。
    apex["com.android.tzdata"] = etc("tz", {tzdata = rom_file("tzdata")})
  end
  if service.hal then
    local hw = read_only_namespace({[service.target] = rom_file(service.target)})
    apex["com.android.hardware." .. service.hal] = read_only_namespace({
      bin = read_only_namespace({hw = hw}), lib64 = read_only_namespace({}),
    })
  end
  if service.writer and stats then
    local programs = read_only_namespace({clatd = rom_file("clatd")})
    local bin = read_only_namespace({["for-system"] = programs})
    apex["com.android.tethering"] = read_only_namespace({bin = bin})
  end
  -- HALやARTの追加ファイルを他のサービスへ公開しない。
  if not next(apex) then
    base_apex = base_apex or read_only_namespace({["com.android.runtime"] = runtime_apex})
    files.apex = base_apex
  else
    apex["com.android.runtime"] = runtime_apex
    files.apex = read_only_namespace(apex)
  end
  return read_only_namespace(files)
end
