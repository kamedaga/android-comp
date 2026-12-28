local L4 = require("L4")
local files = {}

function files.rom(name)
  return L4.Env.rom:query(name)():m("r")
end

function files.namespace(entries)
  return L4.default_loader:create_namespace(entries):m("r")
end

-- ゲストの初期ROMに他の実行ファイル、起動スクリプト、設定を含めない。
-- / 以下の公開範囲は各サービスの linux_files で別に指定する。
function files.startup(target)
  return files.namespace({
    ["capcomp-runtime"] = files.rom("capcomp-runtime"),
    [target] = files.rom(target),
  })
end

-- 配布版の起動用ファイル。netbpfload の名前空間に iptables を公開しない。
function files.network(name, props)
  local rom = files.rom
  local libs = {}
  for _, name in ipairs({"libc", "libm", "libdl", "libdl_android", "libbase", "libbinder",
                         "libbinder_ndk", "libutils", "libcutils", "libvndksupport",
                         "libapexsupport", "liblog", "libc++", "libselinux", "libpcre2",
                         "libpackagelistparser", "libz"}) do
    libs[name .. ".so"] = rom(name .. ".so")
  end
  libs["ld-android.so"] = rom("linker64")
  local programs = {linker64 = rom("linker64"), netd = rom("netd"), bpfloader = rom("bpfloader")}
  if name == "netd" then
    for _, cmd in ipairs({"iptables", "ip6tables", "iptables-restore", "ip6tables-restore"}) do
      programs[cmd] = rom("iptables")
    end
  end
  local etc = {
    ["cgroups.json"] = rom("cgroups.json"),
    ["task_profiles.json"] = rom("task_profiles.json"),
    init = {["netbpfload.rc"] = rom("netbpfload.rc")},
  }
  return files.namespace({
    etc = etc,
    system = {["build.prop"] = rom("build.prop"), bin = programs, lib64 = libs, etc = etc},
    linkerconfig = {["ld.config.txt"] = rom("android-ld.config.txt")},
    dev = {__properties__ = props:m("r")},
    apex = {["com.android.runtime"] = {bin = programs, lib64 = {bionic = libs}},
            ["com.android.tethering"] = {bin = {netbpfload = rom("netbpfload")},
              etc = {bpf = {net_shared = {["clatd.o"] = rom("clatd.o")}, netd_shared = {["netd.o"] = rom("netd.o")}}}}}
  })
end

return files
