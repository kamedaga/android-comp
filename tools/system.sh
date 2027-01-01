#!/usr/bin/env bash
set -euo pipefail
# WSLの非ログインシェルでもe2fsprogsのdebugfsを参照できるようにする。
export PATH="$PATH:/usr/sbin"

cd "$(dirname "$0")/.."
project_dir=$PWD
if [[ -n ${ANDROID_FRAMEWORK_DIR:-} ]]; then test -d "$ANDROID_FRAMEWORK_DIR"; exit; fi
work_dir=$PWD/build/system
sdk=${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/Android/Sdk}}
if [[ -z ${ANDROID_HOME:-}${ANDROID_SDK_ROOT:-} && -d ../Android/Sdk ]]; then sdk=$PWD/../Android/Sdk; fi
image=${ANDROID_SYSTEM_IMAGE:-$sdk/system-images/android-36/default/x86_64/system.img}
vendor=${ANDROID_VENDOR_IMAGE:-$(dirname "$image")/vendor.img}
key=$(stat -Lc "%d:%i:%s:%y" "$image" "$vendor" tools/{system.sh,android-*.py,android_elf.py})
key="$key timeout=${ANDROID_HW_TIMEOUT_MULTIPLIER:-}"
if [[ -s $work_dir/framework.tar && -f $work_dir/.source && $(cat "$work_dir/.source") == "$key" ]]; then exit 0; fi
cache="$work_dir/android-image"
mkdir -p "$cache"

# API 36 revision 2の配布イメージではext4が3 MiBから始まる。形式が違えば誤抽出せず停止する。
magic=$(od -An -tx1 -j $((3*1024*1024+1080)) -N2 "$image" | tr -d ' \n')
[[ "$magic" == 53ef ]] || { echo "Unsupported Android system image layout." >&2; exit 1; }
blocks=$(od -An -tu4 -j $((3*1024*1024+1028)) -N4 "$image")
log_block=$(od -An -tu4 -j $((3*1024*1024+1048)) -N4 "$image")
bytes=$((blocks * (1024 << log_block)))
dd if="$image" of="$cache/system.ext4" iflag=skip_bytes,count_bytes bs=1M skip=$((3*1024*1024)) count="$bytes" status=none

# APEX内のリンカとライブラリを配布ELFのまま取り出す。
debugfs -R "dump /system/apex/com.android.runtime.apex $cache/runtime.apex" "$cache/system.ext4"
unzip -oq "$cache/runtime.apex" apex_payload.img -d "$cache"
debugfs -R "dump /bin/linker64 $work_dir/linker64" "$cache/apex_payload.img"
for library in libc.so libm.so libdl.so libdl_android.so; do
    debugfs -R "dump /lib64/bionic/$library $work_dir/$library" "$cache/apex_payload.img"
done
cp "$work_dir/linker64" "$work_dir/ld-android.so"
for library in libcrypto.so liblog.so libselinux.so libz.so libc++.so libpcre2.so libpackagelistparser.so; do
    debugfs -R "dump /system/lib64/$library $work_dir/$library" "$cache/system.ext4"
done
for file in linker64 libc.so libm.so libdl.so libdl_android.so; do
    readelf -h "$work_dir/$file" >/dev/null
done

# linkerconfigが通常生成する検索先のうち、この構成で公開するものを指定する。
cat >"$work_dir/android-ld.config.txt" <<'CONFIG'
dir.system = /system/bin
dir.vendor = /vendor/bin
[system]
namespace.default.search.paths = /system/${LIB}:/apex/com.android.runtime/${LIB}/bionic
[vendor]
namespace.default.search.paths = /vendor/${LIB}:/apex/com.android.runtime/${LIB}/bionic
CONFIG

# API 36 rev.2 の vendor.img では先頭1 MiBがGPT。systemと同じSDKのHALを使う。
[[ $(od -An -tx1 -j $((1024*1024+1080)) -N2 "$vendor" | tr -d ' \n') == 53ef ]] ||
    { echo "Unsupported Android vendor image layout." >&2; exit 1; }
dd if="$vendor" of="$cache/vendor.ext4" bs=1M skip=1 status=none
printf 'u:r:hal_power_default:s0' >"$work_dir/sm-power"
printf 'u:r:hal_power_stats_default:s0' >"$work_dir/sm-pstats"
printf 'u:r:hal_light_default:s0' >"$work_dir/sm-lights"
printf 'u:r:hal_thermal_default:s0' >"$work_dir/sm-thermal"
printf 'u:r:system_suspend:s0' >"$work_dir/sm-suspend"
printf 'u:r:apexd:s0' >"$work_dir/sm-apexd"
printf 'u:r:system_server:s0' >"$work_dir/sm-system"
printf 'u:r:servicemanager:s0' >"$work_dir/sm-self"
printf '1\n' >"$work_dir/sm-one"
printf '2\n' >"$work_dir/sm-two"
printf '3\n' >"$work_dir/sm-three"
# selinux_status_pageのversion、sequence、enforcing、policyload、deny_unknown。
python3 -c 'import struct,sys;sys.stdout.buffer.write(struct.pack("<5I",1,0,1,1,1).ljust(4096,b"\0"))' >"$work_dir/sm-status"
cat >"$work_dir/sm-access" <<'RULES'
u:r:servicemanager:s0 u:object_r:service_manager_service:s0 1 1
RULES
for name in bin/servicemanager bin/bootstrap/linker64 lib64/libvintf.so lib64/libtinyxml2.so lib64/libperfetto_c.so etc/selinux/plat_service_contexts; do
    target=${name##*/}
    if [[ $name == bin/bootstrap/* ]]; then target=bootstrap-linker64; fi
    debugfs -R "dump /system/$name $work_dir/$target" "$cache/system.ext4"
done
for library in libbinder.so libbinder_ndk.so libbase.so libutils.so libcutils.so libvndksupport.so libapexsupport.so; do
    debugfs -R "dump /system/lib64/$library $work_dir/$library" "$cache/system.ext4"
done
# デバッグ用に以前抽出したファイルが残っていても、欠落を見逃さない。
extract_files() {
    local source=$1 path target
    shift
    for path in "$@"; do
        target="$work_dir/${path##*/}"
        rm -f -- "$target"
        debugfs -R "dump $path $target" "$source"
        [[ -s "$target" ]] || { echo "Missing Android file: $path" >&2; exit 1; }
    done
}

display_services() {
    python3 "$project_dir/tools/android-display.py" "$work_dir"
    extract_files "$cache/system.ext4" /system/etc/cgroups.json /system/etc/task_profiles.json
    printf 'u:r:hal_graphics_allocator_default:s0' >"$work_dir/sm-gralloc"
    echo 'mapper/virtio u:object_r:hal_graphics_allocator_service:s0' >>"$work_dir/plat_service_contexts"
    printf 'u:r:hal_health_default:s0' >"$work_dir/sm-health"
    printf 'u:r:hal_sensors_default:s0' >"$work_dir/sm-sensors"
    printf 'u:r:hal_gatekeeper_default:s0' >"$work_dir/sm-gate"
    printf 'u:r:hal_keymint_default:s0' >"$work_dir/sm-keymint"
    printf 'u:r:keystore:s0' >"$work_dir/sm-keystore"
    printf 'u:r:hwservicemanager:s0' >"$work_dir/sm-hwsm"
    printf 'u:r:mediametrics:s0' >"$work_dir/sm-metrics"
    printf 'u:r:hal_camera_default:s0' >"$work_dir/sm-camhal"
    printf 'u:r:cameraserver:s0' >"$work_dir/sm-camera"
    printf 'ro.boot.qemu.legacy_fake_camera=true\n' >>"$work_dir/build.prop"
    printf 'u:r:mediaserver:s0' >"$work_dir/sm-media"
    printf 'u:r:hal_audio_default:s0' >"$work_dir/sm-audiohal"
    printf 'u:r:audioserver:s0' >"$work_dir/sm-audio"
    cat >>"$work_dir/sm-access" <<'RULES'
u:r:hwservicemanager:s0 u:object_r:hidl_base_hwservice:s0 2 3
u:r:hwservicemanager:s0 u:object_r:hidl_manager_hwservice:s0 2 3
u:r:hwservicemanager:s0 u:object_r:hidl_token_hwservice:s0 2 3
u:r:hal_audio_default:s0 u:object_r:hal_audio_hwservice:s0 2 3
u:r:hal_audio_default:s0 u:object_r:hidl_base_hwservice:s0 2 3
u:r:audioserver:s0 u:object_r:hidl_manager_hwservice:s0 2 2
u:r:audioserver:s0 u:object_r:hal_audio_service:s0 1 2
u:r:audioserver:s0 u:object_r:hal_audio_hwservice:s0 2 2
u:r:audioserver:s0 u:object_r:audioserver_service:s0 1 3
RULES
    printf 'u:r:gatekeeperd:s0' >"$work_dir/sm-gkd"
    printf 'u:r:lmkd:s0' >"$work_dir/sm-lmkd"
    # L4ReにはLinuxのPSIがないため、lmkdの制御接続を使い、圧力監視は登録しない。
    printf '\nro.lmk.psi_partial_stall_ms=0\nro.lmk.psi_complete_stall_ms=0\n' >>"$work_dir/build.prop"
    debugfs -R 'cat /etc/selinux/vendor_service_contexts' "$cache/vendor.ext4" 2>/dev/null |
        awk '$1 == "android.hardware.security.sharedsecret.ISharedSecret/gatekeeper" ||
             $1 == "android.hardware.camera.provider.ICameraProvider/internal/1"' >>"$work_dir/plat_service_contexts"
    printf "ro.boot.fstab_suffix=virtio\n" >>"$work_dir/build.prop"
    # KeyMint用の版情報とSdkSetupが前提にする初期USB設定を配布イメージから読む。
    # ctl.startの許可やホスト側のadb接続は追加しない。
    debugfs -R 'cat /system/build.prop' "$cache/system.ext4" 2>/dev/null |
        grep -E '^(ro\.build\.version\.(security_patch|release_or_codename)|persist\.sys\.usb\.config)=' >>"$work_dir/build.prop"
    debugfs -R 'cat /build.prop' "$cache/vendor.ext4" 2>/dev/null |
        grep -E '^(ro\.vendor\.build\.security_patch|ro\.product\.first_api_level)=' >>"$work_dir/build.prop"
    printf 'u:r:vold:s0' >"$work_dir/sm-vold"
    printf 'u:r:artd:s0' >"$work_dir/sm-artd"
    printf 'u:r:shell:s0' >"$work_dir/sm-shell"
    extract_files "$cache/system.ext4" /system/bin/cmd
    printf 'u:r:installd:s0' >"$work_dir/sm-installd"
    awk 'function provide(domain) {
        print "u:r:" domain ":s0", $2, "1 3"
        print "u:r:system_server:s0", $2, "1 2"
    }
    $1 == "android.hardware.health.IHealth/default" {provide("hal_health_default")}
    $1 == "android.hardware.sensors.ISensors/default" {provide("hal_sensors_default")}
    $1 == "vold" {provide("vold")}
    $1 == "android.system.vold.IVold/default" {print "u:r:vold:s0", $2, "1 2"}
    $1 == "installd" {provide("installd")}
    $1 == "artd" {provide("artd")}
    $1 == "package" {print "u:r:shell:s0", $2, "1 2"}
    $1 == "android.hardware.camera.provider.ICameraProvider/internal/1" {
        print "u:r:hal_camera_default:s0", $2, "1 3"
    }
    # cameraserverは配布ポリシー上のbinderservicedomain。ユーザー切替通知の権限照会に使う。
    $1 == "permission" {print "u:r:cameraserver:s0", $2, "1 2"}
    $1 == "media.camera" {
        provide("cameraserver")
        print "u:r:untrusted_app:s0", $2, "1 2"
    }
    $1 == "android.service.gatekeeper.IGateKeeperService" {provide("gatekeeperd")}
    $1 == "android.system.keystore2.IKeystoreService/default" ||
    $1 ~ /^android\.security\.(apc|authorization|compat|legacykeystore|maintenance|metrics)$/ {
        provide("keystore")
    }
    $1 ~ /^android\.hardware\.security\.(keymint|secureclock|sharedsecret)\.[A-Za-z]+\/default$/ {
        print "u:r:hal_keymint_default:s0", $2, "1 3"
        print "u:r:keystore:s0", $2, "1 2"
    }
    $1 == "android.hardware.security.sharedsecret.ISharedSecret/gatekeeper" {
        print "u:r:keystore:s0", $2, "1 2"
    }
    $1 == "android.hardware.gatekeeper.IGatekeeper/default" {
        print "u:r:hal_gatekeeper_default:s0", $2, "1 3"
        print "u:r:gatekeeperd:s0", $2, "1 2"
    }
    $1 == "dnsresolver" || $1 == "netd" || $1 == "mdns" || $1 == "android.system.net.netd.INetd/default" {
        print "u:r:netd:s0", $2, "1 3"
    }
    ' "$work_dir/plat_service_contexts" >>"$work_dir/sm-access"
    # SDKでsystem_serverに登録が許された型と、実際のサービス名の共通部分を使う。
    extract_files "$cache/system.ext4" /system/etc/selinux/{plat_sepolicy.cil,plat_seapp_contexts}
    # Launcherで扱う_appの汎用規則が配布イメージと一致することを確認する。
    grep -q '^user=_app seinfo=platform domain=platform_app ' "$work_dir/plat_seapp_contexts"
    grep -q '^user=_app isPrivApp=true domain=priv_app ' "$work_dir/plat_seapp_contexts"
    printf 'u:r:platform_app:s0' >"$work_dir/sm-platform"
    printf 'u:r:priv_app:s0' >"$work_dir/sm-priv"
    grep -q '^user=network_stack seinfo=network_stack domain=network_stack ' "$work_dir/plat_seapp_contexts"
    grep -Fxq '(allow system_server system_server_service (service_manager (add find)))' "$work_dir/plat_sepolicy.cil"
    grep -Fxq '(allow untrusted_app_all app_api_service (service_manager (find)))' "$work_dir/plat_sepolicy.cil"
    awk 'NR == FNR {
        # 公開APIとシステムAPIを区別し、配布ポリシーが許した検索だけを展開する。
        if ($1 == "(typeattributeset" && ($2 == "app_api_service" || $2 == "system_api_service")) {
            for (i = 3; i <= NF; ++i) {
                gsub(/[()]/, "", $i)
                if (length($i)) api[$2, "u:object_r:" $i ":s0"] = 1
            }
        }
        if ($0 == "(allow netd netd_listener_service (service_manager (find)))")
            print "u:r:netd:s0 u:object_r:netd_listener_service:s0 1 2"
        # 隔離プロセスは isolated_app / isolated_app_all の明示的な検索先に限定。
        if ($1 == "(allow" && ($2 == "isolated_app" || $2 == "isolated_app_all") &&
            $4 == "(service_manager" && $5 == "(find)))" && NF == 5)
            print "u:r:isolated_app:s0 u:object_r:" $3 ":s0 1 2"
        if ($1 == "(allow" && ($2 == "untrusted_app" || $2 == "untrusted_app_all") &&
            $4 == "(service_manager" && $5 == "(find)))" && NF == 5) {
            domains["untrusted_app"] = 1
            clients["untrusted_app", $3] = 1
        }
        if ($1 == "(allow" && ($2 == "platform_app" || $2 == "priv_app" || $2 == "network_stack") &&
            $4 == "(service_manager" && $5 == "(find)))" && NF == 5) {
            domains[$2] = 1
            clients[$2, $3] = 1
        }
        if (($2 == "mediametrics" || $2 == "mediaserver") &&
            $0 == "(allow " $2 " " $2 "_service (service_manager (add find)))")
            print "u:r:" $2 ":s0 u:object_r:" $3 ":s0 1 3"
        # 各ネイティブサービスの検索先は配布ポリシーの直接許可に限る。
        if ($1 == "(allow" && ($2 == "audioserver" || $2 == "surfaceflinger" ||
                               $2 == "mediametrics" || $2 == "mediaserver" || $2 == "cameraserver") &&
            $4 == "(service_manager" && $5 == "(find)))" && NF == 5)
            print "u:r:" $2 ":s0 u:object_r:" $3 ":s0 1 2"
        # Watchdogが診断対象のPIDを列挙するためのSDK側の許可。
        if ($0 == "(allow system_server servicemanager (service_manager (list)))")
            print "u:r:system_server:s0 u:r:servicemanager:s0 1 4"
        # 登録通知の購読にもfindが必要。配布ポリシーの直接許可だけを読み取る。
        if ($1 == "(allow" && $2 == "system_server" && $4 == "(service_manager" &&
            $5 == "(find)))" && NF == 5)
            lookup["u:object_r:" $3 ":s0"] = 1
        # batterypropertiesなど、属性を介さず個別に許可した型もある。
        if ($1 == "(allow" && $2 == "system_server" && $4 == "(service_manager" &&
            $5 == "(add" && $6 == "find)))" && NF == 6)
            services["u:object_r:" $3 ":s0"] = 1
        if ($1 == "(typeattributeset" && $2 == "system_server_service") {
            for (i = 3; i <= NF; ++i) {
                gsub(/[()]/, "", $i)
                services["u:object_r:" $i ":s0"] = 1
            }
        }
        next
    }
    ("app_api_service", $2) in api { print "u:r:untrusted_app:s0", $2, "1 2" }
    {
        split($2, context, ":")
        for (client in domains) {
            if ((client, context[3]) in clients ||
                ((client, "app_api_service") in clients && ("app_api_service", $2) in api) ||
                ((client, "system_api_service") in clients && ("system_api_service", $2) in api))
                print "u:r:" client ":s0", $2, "1 2"
        }
    }
    $2 in services { print "u:r:system_server:s0", $2, "1 3"; next }
    $2 in lookup && $1 ~ /^(dnsresolver|netd|media\.audio_policy|media\.audio_flinger|media\.metrics|media\.player)$/ { print "u:r:system_server:s0", $2, "1 2" }
    ' "$work_dir/plat_sepolicy.cil" "$work_dir/plat_service_contexts" | sort -u >>"$work_dir/sm-access"
    # SDKのhal_graphics_allocator_clientにはsystem_serverと非isolatedのappdomainが含まれる。
    # GraphicBufferMapperはmapperのロード前にIAllocatorの宣言を照会する。
    grep -Fxq '(allow hal_graphics_allocator_client hal_graphics_allocator_service (service_manager (find)))' "$work_dir/plat_sepolicy.cil"
    for client in system_server untrusted_app platform_app priv_app; do
        echo "u:r:$client:s0 u:object_r:hal_graphics_allocator_service:s0 1 2" >>"$work_dir/sm-access"
    done
    printf 'u:r:surfaceflinger:s0' >"$work_dir/sm-sf"
    printf 'u:r:hal_graphics_composer_default:s0' >"$work_dir/sm-hwc"
    # ページアウトしない RAM 上の WebView を PinnerService で二重に固定しない。
    cat >>"$work_dir/build.prop" <<'PROPS'
pinner.pin_webview_size=0
ro.sf.lcd_density=160
ro.hardware.egl=mesa
ro.hardware.gralloc=virtio
ro.vendor.hwcomposer.mode=client
ro.vendor.hwcomposer.display_finder_mode=drm
service.sf.prime_shader_cache=0
ro.surface_flinger.use_color_management=false
PROPS
    # 低速な仮想環境でアプリ起動時のANRを切り分ける。未指定ならSDKの既定値を保つ。
    if [[ -n ${ANDROID_HW_TIMEOUT_MULTIPLIER:-} ]]; then
        [[ $ANDROID_HW_TIMEOUT_MULTIPLIER =~ ^[1-9][0-9]?$ ]] ||
            { echo "Expected an Android timeout multiplier from 1 to 99." >&2; exit 1; }
        printf '\nro.hw_timeout_multiplier=%s\n' "$ANDROID_HW_TIMEOUT_MULTIPLIER" >>"$work_dir/build.prop"
    fi
    cat >>"$work_dir/sm-access" <<'RULES'
u:r:hal_graphics_allocator_default:s0 u:object_r:hal_graphics_allocator_service:s0 1 3
u:r:hal_graphics_composer_default:s0 u:object_r:hal_graphics_allocator_service:s0 1 2
u:r:hal_graphics_composer_default:s0 u:object_r:hal_graphics_composer_service:s0 1 3
u:r:surfaceflinger:s0 u:object_r:hal_graphics_composer_service:s0 1 2
u:r:hal_camera_default:s0 u:object_r:hal_graphics_allocator_service:s0 1 2
u:r:cameraserver:s0 u:object_r:hal_graphics_allocator_service:s0 1 2
u:r:surfaceflinger:s0 u:object_r:hal_graphics_allocator_service:s0 1 2
u:r:surfaceflinger:s0 u:object_r:surfaceflinger_service:s0 1 3
RULES
}
# ARTは圧縮APEX、依存ライブラリの一部は通常のAPEXに格納される。
extract_apex() {
    local package=$1 archive="$cache/$1" payload="$cache/$1.img"
    shift
    debugfs -R "dump /system/apex/com.android.$package $archive" "$cache/system.ext4"
    if [[ $package == *.capex ]]; then
        unzip -p "$archive" original_apex >"$archive.apex"
        archive="$archive.apex"
    fi
    unzip -p "$archive" apex_payload.img >"$payload"
    extract_files "$payload" "$@"
}

sed -i '/^\[system\]/a namespace.default.visible = true' "$work_dir/android-ld.config.txt"
extract_apex tzdata.apex /etc/tz/{tzdata,tz_version} /etc/tz/versioned/9/icu/{metaZones,timezoneTypes,windowsZones,zoneinfo64}.res
printf "%s\n" libc.so libdl.so liblog.so libm.so libz.so libnativehelper.so >"$work_dir/public.libraries.txt"
# ELFはPython側で再帰的に選ぶ。ここでは必要なAPEXとICUデータだけを展開する。
extract_apex os.statsd.apex
extract_apex i18n.apex /etc/icu/icudt76l.dat /javalib/core-icu4j.jar
extract_apex art.capex
python3 "$project_dir/tools/android-framework.py" "$work_dir" "$image"
printf '%s\n' libjnigraphics.so libcompiler_rt.so libandroid.so libstdc++.so \
    libOpenSLES.so libEGL.so libGLESv1_CM.so libGLESv2.so libnativewindow.so \
    libaaudio.so libmediandk.so libwebviewchromium_plat_support.so >>"$work_dir/public.libraries.txt"
extract_files "$cache/system.ext4" /system/etc/preloaded-classes /system/framework/framework-res.apk
    # system_server起動時に公開するBinderサービスを明示する。
    awk '
        $1 ~ /^(system_server_dumper|platform_compat|platform_compat_native|protolog_configuration)$/ ||
        $1 ~ /^(file_integrity|device_identifiers|feature_flags|uri_grants|powerstats)$/ ||
        $1 ~ /^(activity_task|batterystats|appops|dataloader_manager|power|thermalservice|recovery|lights|display)$/ ||
        $1 == "memtrack.proxy" || $1 == "android.frameworks.stats.IStats/default" {
            print "u:r:system_server:s0", $2, "1 3"
        }
        # HALの登録は提供元だけ、system_serverには検索だけを許す。
        function provide(domain) {
            print "u:r:" domain ":s0", $2, "1 3"
            print "u:r:system_server:s0", $2, "1 2"
        }
        $1 == "android.system.suspend.ISystemSuspend/default" ||
        $1 ~ /^(suspend_control|suspend_control_internal)$/ {provide("system_suspend")}
        $1 == "android.hardware.power.IPower/default" {provide("hal_power_default")}
        $1 == "android.hardware.power.stats.IPowerStats/default" {provide("hal_power_stats_default")}
        $1 == "android.hardware.thermal.IThermal/default" {provide("hal_thermal_default")}
        $1 == "android.hardware.light.ILights/default" {provide("hal_light_default")}
        $1 == "apexservice" {provide("apexd")}
        $1 == "vold" {print "u:r:apexd:s0", $2, "1 2"}
        $1 ~ /^(window|installd|activity|alarm|incremental|SurfaceFlingerAIDL)$/ ||
        $1 == "android.hardware.memtrack.IMemtrack/default" {
            print "u:r:system_server:s0", $2, "1 2"
        }
    ' "$work_dir/plat_service_contexts" | sort -u >>"$work_dir/sm-access"
display_services
printf 'u:r:untrusted_app:s0' >"$work_dir/sm-app"
printf 'u:r:zygote:s0' >"$work_dir/sm-zygote"
# Zygote と artd の双方に、事前生成時と同じ Boot image と GC を指定する。
cp "$work_dir/build.prop" "$work_dir/art-build.prop"
cat >>"$work_dir/art-build.prop" <<'PROPS'
ro.zygote=zygote64
dalvik.vm.boot-image=/system/framework/boot.art
dalvik.vm.usejitprofiles=true
dalvik.vm.dex2oat64.enabled=true
dalvik.vm.dex2oat-threads=2
dalvik.vm.dex2oat-flags=--runtime-arg -Xgc:CC --runtime-arg -Xnorelocate
PROPS
echo "$key" >"$work_dir/.source"
