"""配布イメージのELF依存関係をたどり、Framework試験の起動モジュールを選ぶ。"""
from contextlib import contextmanager
import gzip
import io
from pathlib import Path
import re
import subprocess
import sys
import tarfile
import tempfile
import zipfile
import zlib

work = Path(sys.argv[1])
cache = work / "android-image"
system = cache / "system.ext4"


def debugfs(image, command):
    return subprocess.check_output(["debugfs", "-R", command, image], stderr=subprocess.DEVNULL)


def extract(image, path):
    target = work / Path(path).name
    target.unlink(missing_ok=True)
    debugfs(image, f'dump {path} "{target}"')
    if not target.is_file() or not target.stat().st_size:
        sys.exit(f"Missing {path} in {image.name}")
    return target


def add_bytes(archive, path, data):
    entry = tarfile.TarInfo(path)
    entry.size = len(data)
    archive.addfile(entry, io.BytesIO(data))


def add_compressed(archive, path, data):
    add_bytes(archive, path + ".z", len(data).to_bytes(4, "little") + zlib.compress(data, 1))


def package_fonts(archive):
    # 言語ごとの代替フォントは端末の設定から選ばれるので、SDK内の組をそのまま公開する。
    for name in ("fonts.xml", "font_fallback.xml"):
        path = "system/etc/" + name
        add_compressed(archive, path, debugfs(system, "cat /" + path))
    for row in debugfs(system, "ls -p /system/fonts").decode().splitlines():
        if row.startswith("/") and row.split("/")[5].endswith((".ttf", ".otf", ".ttc")):
            path = "system/fonts/" + row.split("/")[5]
            add_compressed(archive, path, debugfs(system, "cat /" + path))


@contextmanager
def partition(image, name, offset_mib):
    # API 36 revision 2 のsystem.img内には複数のext4がある。
    # ラベルを確認してから対象のパーティションだけを一時的に取り出す。
    with image.open("rb") as source, tempfile.NamedTemporaryFile(dir=cache) as ext:
        start = offset_mib * 1024 * 1024
        source.seek(start + 1024)
        header = source.read(1024)
        if header[56:58] != b"\x53\xef" or header[120:136].rstrip(b"\0") != name.encode():
            sys.exit(f"Unsupported {name} layout")
        blocks = int.from_bytes(header[4:8], "little")
        size = blocks * (1024 << header[24])
        if size > image.stat().st_size - start:
            sys.exit(f"Truncated {name} partition")
        subprocess.run(["dd", f"if={image}", f"of={ext.name}", "bs=1M", "iflag=skip_bytes,count_bytes",
                        f"skip={start}", f"count={size}", "status=none"], check=True)
        yield ext.name


def package_vintf(archive, image, mount):
    # libvintfが端末のtarget-levelに合う行列を選ぶ。版を決め打ちしない。
    root = "/system/etc/vintf" if mount == "system" else "/etc/vintf"
    for directory in ("", "/manifest"):
        for name in regular_names(image, root + directory):
            if not name.endswith(".xml"):
                continue
            relative = directory + "/" + name
            data = debugfs(image, "cat " + root + relative)
            if not data:
                sys.exit(f"Empty VINTF file: {mount}/etc/vintf{relative}")
            add_bytes(archive, mount + "/etc/vintf" + relative, data)


def package_platform_apps(archive, image):
    def add_apps(partition_image, directory, apps):
        mount, folder = directory.split("/", 1)
        for app in apps:
            path = f"/{folder}/{app}/{app}.apk"
            data = debugfs(partition_image, "cat " + path)
            if not data:
                sys.exit(f"Missing {mount}{path}")
            add_compressed(archive, mount + path, data)

    with partition(image, "product", 1131) as product:
        package_vintf(archive, product, "product")
        # ModuleInfoProviderはActivityManager起動時に製品側のモジュール一覧を参照する。
        # Launcher3の初期配置はIntentから決まる。解決先のAPKも製品イメージから渡す。
        add_apps(product, "product/app", (
            "ModuleMetadata", "Camera2", "Gallery2", "messaging", "Calendar",
            "DeskClock", "QuickSearchBox", "Browser2", "webview",
        ))
        add_apps(product, "product/priv-app", ("Contacts", "Dialer"))
    with partition(image, "system_ext", 923) as ext:
        package_vintf(archive, ext, "system_ext")
        from android_elf import package
        package("hwsm", ext, "/bin/hwservicemanager")
        with tarfile.open(work / "hwsm.tar", "a") as hw:
            for path in ("/etc/vintf/manifest.xml", "/etc/vintf/manifest/android.hidl.allocator@1.0-service.xml"):
                add_bytes(hw, "system_ext" + path, debugfs(ext, "cat " + path))
        # ユーザー解除前のHOMEはSettings内のFallbackHomeが提供する。
        add_apps(ext, "system_ext/priv-app", ("Launcher3QuickStep", "SystemUI", "SdkSetup", "Settings"))


def apex_version(path, name):
    # API 36 の ApexManifest はフィールド1が名前、2がバージョン（varint）。
    with zipfile.ZipFile(path) as package:
        manifest = package.read("apex_manifest.pb")
    prefix = bytes([10, len(name)]) + name.encode() + bytes([16])
    if manifest.startswith(prefix):
        version = 0
        for i, byte in enumerate(manifest[len(prefix):len(prefix) + 10]):
            version |= (byte & 127) << (7 * i)
            if byte < 128:
                return version
    sys.exit(f"Invalid ApexManifest: {path}")


apex_apps = {
    "permission": ("priv-app", "PermissionController"),
    "mediaprovider": ("priv-app", "MediaProvider"),
    # AppOpsの権限表は心拍数などの権限定義をこのAPKから取得する。
    "healthfitness": ("priv-app", "HealthConnectController"),
    "extservices": ("priv-app", "ExtServices-sminus"),
    "adservices": ("app", "SdkSandbox"),
    "wifi": ("priv-app", "ServiceWifiResources"),
    "tethering": ("priv-app", "ServiceConnectivityResources"),
}
active_apexes = ("runtime", "tzdata", *apex_apps)
# JNIの依存解決までペイロードを残す。APKを持たないAPEXも対象になる。
jni_apexes = ("tethering", "conscrypt", "adbd", "appsearch")


def package_apexd(libs):
    # apexdにはFrameworkのJARを渡さず、配布パッケージとその読取り専用のマウント情報を渡す。
    mounts = []
    with tarfile.open(work / "apexd.tar", "w", format=tarfile.USTAR_FORMAT) as archive:
        for lib in sorted(set(libs) - platform):
            add_compressed(archive, "system/lib64/" + lib, (work / lib).read_bytes())
        for index, module in enumerate(active_apexes):
            path = cache / (module + ".apex")
            name = "com.android." + module
            version = apex_version(path, name)
            backing = f"system/apex/{name}.apex"
            add_bytes(archive, backing + ".rom", b"")
            add_bytes(archive, f"sys/block/loop{index}/loop/backing_file", f"/{backing}\n".encode())
            mounts.append(f"/dev/block/loop{index} /apex/{name}@{version} ext4 ro 0 0\n")
        add_bytes(archive, "proc/mounts", "".join(mounts).encode())


def regular_names(image, directory):
    for row in debugfs(image, f"ls -p {directory}").decode().splitlines():
        if row.startswith("/") and row.split("/")[2].startswith("100"):
            yield row.split("/")[5]


def package_vendor_hals(vintf):
    vendor = cache / "vendor.ext4"
    vintf.add(extract(vendor, "/etc/vintf/manifest.xml"), "vendor/etc/vintf/manifest.xml")
    # APEX内の宣言はservicemanager専用のVINTF断片ディレクトリにまとめる。
    for module in ("power", "thermal"):
        package = "com.android.hardware." + module
        image = cache / (module + ".img")
        with zipfile.ZipFile(extract(vendor, "/apex/" + package + ".apex")) as apex:
            image.write_bytes(apex.read("apex_payload.img"))
        for name in regular_names(image, "/bin/hw"):
            extract(image, "/bin/hw/" + name)
        for name in regular_names(image, "/etc/vintf"):
            vintf.add(extract(image, "/etc/vintf/" + name), "vendor/etc/vintf/manifest/" + name)
        if module == "power":
            with tarfile.open(work / "power.tar", "w", format=tarfile.USTAR_FORMAT) as archive:
                for name in regular_names(image, "/lib64"):
                    path = "/lib64/" + name
                    data = debugfs(image, "cat " + path)
                    add_compressed(archive, "apex/" + package + path, data)
                    # L4Reのイメージ生成時にも依存DSOが必要。system側の同名ファイルは保持する。
                    if name not in platform:
                        (work / name).write_bytes(data)

    # APEX外のHALにはvendor側の依存ライブラリを個別に渡す。
    manifests = {"lights": "lights-default.xml"}
    manifests["health"] = "android.hardware.health-service.example.xml"
    sources = {name: (vendor, "/lib64/" + name) for name in regular_names(vendor, "/lib64")}
    for name, xml in manifests.items():
        manifest = "/etc/vintf/manifest/" + xml
        vintf.add(extract(vendor, manifest), "vendor" + manifest)
        binary = f"android.hardware.{name}-service.example"
        sources[binary] = (vendor, "/bin/hw/" + binary)
        libs = dependencies(sources, {binary}, platform)
        with tarfile.open(work / (name + ".tar"), "w", format=tarfile.USTAR_FORMAT) as archive:
            for lib in sorted(set(libs) - platform - {binary}):
                add_compressed(archive, "vendor/lib64/" + lib, (work / lib).read_bytes())


def package_suspend(sources):
    binary = "android.system.suspend-service"
    sources[binary] = (system, "/system/bin/hw/" + binary)
    libs = dependencies(sources, {binary})
    with tarfile.open(work / "suspend.tar", "w", format=tarfile.USTAR_FORMAT) as archive:
        for lib in sorted(set(libs) - platform - {binary}):
            add_compressed(archive, "system/lib64/" + lib, (work / lib).read_bytes())
    # servicemanagerには起動するHALの宣言を公開する。
    with tarfile.open(work / "vintf.tar", "w", format=tarfile.USTAR_FORMAT) as archive:
        package_vendor_hals(archive)
        for name in ("manifest.xml", "manifest/" + binary + ".xml"):
            path = "system/etc/vintf/" + name
            archive.add(extract(system, "/" + path), path)


def libraries():
    sources = {}
    # 同名のライブラリがあればsystemを優先する。APEXへのシンボリックリンクは除く。
    search = [(system, "/system/lib64"), (cache / "apex_payload.img", "/lib64/bionic")]
    for apex in ("art.capex", "i18n.apex", "os.statsd.apex", "tethering", "conscrypt"):
        search.append((cache / (apex + ".img"), "/lib64"))
    search.append((cache / "adbd.img", "/lib64"))
    for module in ("wifi", "appsearch"):
        search.append((cache / (module + ".img"), "/lib64"))
    for image, directory in search:
        for name in regular_names(image, directory):
            sources.setdefault(name, (image, f"{directory}/{name}"))

    # dlopenで追加されるARTのライブラリは通常の依存木に現れない。
    pending = {
        "app_process64", "libstdc++.so", "libandroid.so", "libart.so", "libartpalette-system.so",
        "libjavacore.so", "libopenjdk.so", "libopenjdkjvm.so", "libicu_jni.so",
        "libframework-connectivity-tiramisu-jni.so", "libjavacrypto.so",
    }
    sources["apexd"] = (system, "/system/bin/apexd")
    pending.add("libandroid_servers.so")
    # ユーザーのロック解除時にAppSearchがSystem.loadLibraryで読み込む。
    pending.add("libicing.so")
    # APK の JNI ライブラリが直接参照する公開 NDK ライブラリ。
    pending.update({"libaaudio.so", "libmediandk.so", "libOpenSLES.so", "libEGL.so",
                    "libGLESv1_CM.so", "libGLESv2.so", "libnativewindow.so"})
    # アプリのDEX読込みを通知されると、ArtJniが初めてlibartserviceを開く。
    pending.update({"libartservice.so", "libservice-wifi-jni.so", "libalarm_jni.so", "libservice-connectivity.so",
                    "libandroid_net_connectivity_com_android_net_module_util_jni.so"})
    pending.update(name for name in sources if name.startswith("libmainlinecronet."))
    pending.update({"libstats_jni.so", "libjnigraphics.so", "libcompiler_rt.so",
                    "libdrmframework_jni.so", "libmedia_jni.so", "libaudioeffect_jni.so", "librtp_jni.so",
                    "libframework-connectivity-jni.so", "librs_jni.so", "libvintf_jni.so", "libsoundpool.so", "libwebviewchromium_loader.so",
                    "libwebviewchromium_plat_support.so"})
    sources["app_process64"] = (system, "/system/bin/app_process64")
    package_suspend(sources)
    package_apexd(dependencies(sources, {"apexd"}))
    return dependencies(sources, pending)


def dependencies(sources, pending, provided=()):
    seen = {"ld-android.so", *provided}
    while pending:
        name = pending.pop()
        if name not in sources:
            sys.exit(f"Unresolved Android ELF dependency: {name}")
        binary = extract(*sources[name])
        seen.add(name)
        dynamic = subprocess.check_output(["readelf", "-dW", binary], text=True)
        pending.update(set(re.findall(r"\(NEEDED\).*?\[(.*?)\]", dynamic)) - seen)
    return sorted(seen)


def boot_jars(image, prefix):
    # API 36のclasspaths.pbは各jarにBOOTCLASSPATH(1)とDEX2OATBOOTCLASSPATH(3)を別々に記録する。
    data = debugfs(image, "cat /etc/classpaths/bootclasspath.pb" if prefix else
                   "cat /system/etc/classpaths/bootclasspath.pb")
    for path in re.findall(rb"(/(?:system|apex)/[\w./-]+\.jar)\x10\x01", data):
        path = path.decode()
        if not prefix and path.startswith("/apex/"):
            yield path, work / Path(path).name
        else:
            yield path, extract(image, path.removeprefix(prefix))


def server_jars(image, prefix, kind=2):
    # SYSTEMSERVERCLASSPATH(2)と独立したClassLoader用のJAR(4)を区別する。
    directory = "/etc" if prefix else "/system/etc"
    pb = debugfs(image, f"cat {directory}/classpaths/systemserverclasspath.pb")
    for path in re.findall(rb"(/(?:system|apex)/[\w./-]+\.jar)\x10" + bytes([kind]), pb):
        name = path.decode()
        if name.startswith(prefix + "/"):
            yield name, extract(image, name.removeprefix(prefix))


def classpaths():
    core = dict(boot_jars(cache / "art.capex.img", "/apex/com.android.art"))
    core.update(boot_jars(system, ""))
    mainline = {}
    standalone = {}
    services = dict(server_jars(system, ""))
    # ARTは下のAPEX走査から除外しているため、service-art.jarもここで取得する。
    services.update(server_jars(cache / "art.capex.img", "/apex/com.android.art"))
    for name in jni_apexes:
        (cache / (name + ".img")).unlink(missing_ok=True)
    # APEXごとのclasspathをイメージ内のパスのまま公開する。
    for row in debugfs(system, "ls -p /system/apex").decode().splitlines():
        if not row.startswith("/"):
            continue
        package = row.split("/")[5]
        if not package.endswith((".capex", ".apex")) or package == "com.android.art.capex":
            continue
        archive = extract(system, "/system/apex/" + package)
        with zipfile.ZipFile(archive) as outer:
            apex = io.BytesIO(outer.read("original_apex")) if package.endswith(".capex") else archive
            with zipfile.ZipFile(apex) as inner:
                name = archive.stem.removeprefix("com.android.")
                if name in apex_apps:
                    payload = apex.getvalue() if isinstance(apex, io.BytesIO) else archive.read_bytes()
                    (cache / (name + ".apex")).write_bytes(payload)
                image = cache / (name + ".img" if name in jni_apexes or name in apex_apps else "mainline.img")
                image.write_bytes(inner.read("apex_payload.img"))
        mainline.update(boot_jars(image, "/apex/" + archive.stem))
        services.update(server_jars(image, "/apex/" + archive.stem))
        standalone.update(server_jars(image, "/apex/" + archive.stem, 4))
        archive.unlink()
    if not mainline or "/system/framework/framework.jar" not in core:
        sys.exit("Incomplete Android boot classpath")
    jars = core | mainline
    (work / "framework.classpath").write_text(":".join(jars) + "\n" + ":".join(core) + "\n")
    if not {"/system/framework/services.jar", "/apex/com.android.art/javalib/service-art.jar"} <= services.keys():
        sys.exit("Missing services.jar or service-art.jar")
    # 4はZygoteが個別のClassLoaderで読み込むJAR。通常のクラスパスとは分ける。
    (work / "systemserver.classpath").write_text(":".join(services) + "\n" + ":".join(standalone) + "\n")
    jars.update(standalone)
    jars.update(services)
    return jars


platform = {
    "app_process64", "apexd", "ld-android.so", "libc.so", "libm.so", "libdl.so", "libdl_android.so",
    "libbinder.so", "libbinder_ndk.so", "libbase.so", "libutils.so", "libcutils.so",
    "libvndksupport.so", "libapexsupport.so", "liblog.so", "libc++.so",
}
jars = classpaths()
libs = libraries()
print(f"Framework: {len(libs)} ELF files, {len(jars)} jars")
# 起動モジュール数を抑えるため、追加ファイルを1個の読取り専用Dataspaceにまとめる。
with tarfile.open(work / "framework.tar", "w", format=tarfile.USTAR_FORMAT) as archive:
    package_platform_apps(archive, Path(sys.argv[2]))
    package_vintf(archive, system, "system")
    package_fonts(archive)
    # 物理キーボードのキーコードと文字の対応を配布版のInputReaderに任せる。
    for name in ("keylayout/Generic.kl", "keychars/Generic.kcm", "keychars/Virtual.kcm"):
        path = "system/usr/" + name
        add_bytes(archive, path, debugfs(system, "cat /" + path))
    # TLS の信頼ストアも OS と同じ Conscrypt APEX から配布する。
    for name in regular_names(cache / "conscrypt.img", "/cacerts"):
        add_compressed(archive, "apex/com.android.conscrypt/cacerts/" + name,
                       debugfs(cache / "conscrypt.img", "cat /cacerts/" + name))
    # 対象SDKに応じたmanifestの検査条件は、配布版のCompatConfigから読み込ませる。
    # APEX 側の定義を省くと、未定義の互換変更まで有効と判定される。
    # 例として Android 16 の RESTRICT_LOCAL_NETWORK は Tethering が定義する。
    configs = [(system, "system", "/system/etc/compatconfig")]
    configs.extend((cache / (module + ".img"), "apex/com.android." + module,
                    "/etc/compatconfig") for module in apex_apps)
    for image, root, directory in configs:
        for name in regular_names(image, directory):
            if name.endswith(".xml"):
                add_compressed(archive, f"{root}/etc/compatconfig/{name}",
                               debugfs(image, f"cat {directory}/{name}"))
    # SDKの初期設定アプリが使うWifiServiceは、vendorの機能宣言を見て起動する。
    path = "etc/permissions/android.hardware.wifi.xml"
    add_compressed(archive, "vendor/" + path, debugfs(cache / "vendor.ext4", "cat /" + path))
    # ranchu の仮想背面カメラを PackageManager からも検出できるようにする。
    add_bytes(archive, "vendor/etc/permissions/android.hardware.ethernet.xml",
              b'<permissions><feature name="android.hardware.ethernet" /></permissions>\n')
    add_bytes(archive, "vendor/etc/permissions/android.hardware.camera.xml",
              b'<permissions><feature name="android.hardware.camera" />'
              b'<feature name="android.hardware.camera.any" /></permissions>\n')
    # Launcher3はホーム表示後にウィジェットを列挙する。handheld_core_hardware.xmlの
    # 全機能を宣言すると未搭載のデバイスも有効になるため、必要な機能だけ公開する。
    add_bytes(archive, "vendor/etc/permissions/android.software.app_widgets.xml",
              b'<permissions><feature name="android.software.app_widgets" /></permissions>\n')
    add_bytes(archive, "vendor/etc/permissions/android.software.webview.xml",
              b'<permissions><feature name="android.software.webview" /></permissions>\n')
    # AndroidのDebugが読むLinux ABIの構成。ゲストに提供する機能だけを列挙する。
    config = b"CONFIG_64BIT=y\nCONFIG_X86_64=y\nCONFIG_MMU=y\nCONFIG_FUTEX=y\nCONFIG_EPOLL=y\nCONFIG_EVENTFD=y\n"
    add_bytes(archive, "proc/config.gz", gzip.compress(config, mtime=0))
    # PackageManagerはapexdの返したパスを開き、framework直下のAPKを列挙する。
    # apexdと同じ読取り専用ROMを参照し、両方のアーカイブには列挙用の名前だけ残す。
    (work / "apex.list").write_text("".join(f"{module}.apex\n" for module in active_apexes))
    for module in active_apexes:
        add_bytes(archive, f"system/apex/com.android.{module}.apex.rom", b"")
    # PackageManagerがmanifestのfeatureFlagを配布版と同じ値で評価するために必要。
    # 本体は読取り専用ROMとして公開し、列挙用に名前だけを残す。
    add_bytes(archive, "system/framework/framework-res.apk.rom", b"")
    for path in ("etc/aconfig_flags.pb", "app/ExtShared/ExtShared.apk",
                 "app/Stk/Stk.apk",
                 "etc/llndk.libraries.txt",
                 "etc/permissions/platform.xml",
                 "priv-app/NetworkStack/NetworkStack.apk",
                 "etc/permissions/com.android.networkstack.xml",
                 "framework/android.hidl.base-V1.0-java.jar", "framework/android.hidl.manager-V1.0-java.jar",
                 "framework/android.test.mock.jar", "framework/android.test.runner.jar",
                 "priv-app/CalendarProvider/CalendarProvider.apk",
                 "priv-app/DocumentsUI/DocumentsUI.apk",
                 "priv-app/ExternalStorageProvider/ExternalStorageProvider.apk",
                 "priv-app/DownloadProvider/DownloadProvider.apk",
                 "priv-app/Telecom/Telecom.apk",
                 "priv-app/ContactsProvider/ContactsProvider.apk",
                 "priv-app/TelephonyProvider/TelephonyProvider.apk",
                 "etc/permissions/android.test.base.xml", "framework/android.test.base.jar",
                 "etc/permissions/com.android.location.provider.xml",
                 "etc/permissions/org.apache.http.legacy.xml", "framework/org.apache.http.legacy.jar",
                 "priv-app/PackageInstaller/PackageInstaller.apk",
                 "priv-app/FusedLocation/FusedLocation.apk",
                 "priv-app/Shell/Shell.apk",
                 "priv-app/SettingsProvider/SettingsProvider.apk", "etc/selinux/plat_mac_permissions.xml"):
        add_compressed(archive, "system/" + path, debugfs(system, "cat /system/" + path))
    # APEX内のディレクトリ名のビルド番号は配布版ごとに異なる。
    for module, (root, app) in [*apex_apps.items(), ("tethering", ("priv-app", "TetheringNext"))]:
        image = cache / (module + ".img")
        rows = debugfs(image, f"ls -p /{root}").decode().splitlines()
        directory = next(row.split("/")[5] for row in rows
                         if row.startswith("/") and row.split("/")[5].startswith(app + "@"))
        path = f"/{root}/{directory}/{app}.apk"
        add_compressed(archive, f"apex/com.android.{module}" + path, debugfs(image, "cat " + path))
    # android_platformが同じファイルを公開する。二重に積むとboot32の配置上限を超える。
    for name in sorted(set(libs) - platform):
        path = "system/lib64/" + name
        # boot32のページ表と重ならないよう、ELFをファイル単位で圧縮する。
        add_compressed(archive, path, (work / name).read_bytes())
    for path, jar in jars.items():
        # boot32の配置上限に収める。展開後は配布JARと同じ内容をDataspaceに置く。
        if path == "/system/framework/framework.jar":
            add_bytes(archive, path.lstrip("/") + ".rom", b"")
        else:
            add_compressed(archive, path.lstrip("/"), jar.read_bytes())

# APEXからロードしたクラスのJNIも、配布ELFを既にロードしたdefaultへ解決する。
namespaces = sorted({path.split("/")[2].replace(".", "_") for path in jars if path.startswith("/apex/")})
config = work / "android-ld.config.txt"
lines = ["additional.namespaces = " + ",".join(namespaces)]
for ns in namespaces:
    lines.extend([f"namespace.{ns}.visible = true", f"namespace.{ns}.links = default",
                  f"namespace.{ns}.link.default.allow_all_shared_libs = true"])
layout = config.read_text().replace("[vendor]", "\n".join(lines) + "\n[vendor]")
layout = layout.replace("/vendor/${LIB}:", "/vendor/${LIB}:/system/${LIB}:")
for module in ("power", "thermal"):
    root = "/apex/com.android.hardware." + module
    layout = f"dir.{module} = {root}/bin\n" + layout
    layout += f"[{module}]\nnamespace.default.search.paths = {root}/lib64:/system/lib64:/apex/com.android.runtime/lib64/bionic\n"
for name in ("artd", "art_exec", "dex2oat64", "profman"):
    extract(cache / "art.capex.img", "/bin/" + name)
layout = "dir.art = /apex/com.android.art/bin\n" + layout
layout += "[art]\nnamespace.default.search.paths = /system/lib64:/apex/com.android.runtime/lib64/bionic\n"
config.write_text(layout)

# Build.VERSIONはイメージ固有。VM用のヒープ上限はこの試験のメモリ枠に合わせる。
props = dict(line.split("=", 1) for line in debugfs(system, "cat /system/build.prop").decode().splitlines()
             if "=" in line and not line.startswith("#"))
keys = ["ro.build.version." + key for key in ("sdk", "sdk_full", "release", "codename", "all_codenames")]
keys += ["ro.dalvik.vm.native.bridge", "ro.product.cpu.abi"]
# initの代わりにイメージの識別情報をro.*領域の初期化時に確定する。
props["ro.build.fingerprint"] = props["ro.system.build.fingerprint"]
# PackageManagerが起動時に検査するコンパイル設定も同じ配布イメージに合わせる。
keys.extend(key for key in props if key.startswith("pm.dexopt."))
keys += ["ro.treble.enabled", "ro.build.fingerprint", "ro.build.id", "ro.build.version.incremental", "ro.build.type", "ro.build.tags"]
with (work / "build.prop").open("w") as output:
    for key in keys:
        print(f"{key}={props[key]}", file=output)
    for key in ("ro.product.cpu.abilist", "ro.product.cpu.abilist64"):
        print(f"{key}={props['ro.product.cpu.abi']}", file=output)
    # libcutilsがmemfdのsealとASHMEM_GET_SIZEを実際に検査して選択する。
    print("sys.use_memfd=true", file=output)
    # 公開済みのAPEXを使う。初回起動時のブロックデバイスのマウントは行わない。
    print("apexd.status=ready", file=output)
    print("dalvik.vm.heapsize=128m", file=output)
    print("dalvik.vm.usejit=true", file=output)
    print("dalvik.vm.jdwp-provider=none", file=output)
    print("ro.zygote.disable_gl_preload=true", file=output)
    # Perfettoの収集サービスを起動しない構成なので、プロファイラは無効にする。
    print("dalvik.vm.perfetto_hprof=false", file=output)
    print("dalvik.vm.perfetto_javaheap=false", file=output)
