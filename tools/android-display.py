import io
import zipfile
import tarfile
from android_elf import add, package, read, system, vendor, work

package('sf', system, '/system/bin/surfaceflinger')
package('hwc', vendor, '/bin/hw/android.hardware.graphics.composer3-service.ranchu')
with tarfile.open(work / 'display-vintf.tar', 'w', format=tarfile.USTAR_FORMAT) as archive:
    for name in ("android.system.net.netd-service.xml", "android.system.keystore2-service.xml"):
        path = "/system/etc/vintf/manifest/" + name
        add(archive, path, read(system, path))
    audio_config = [(vendor, "/etc/" + name + ".xml") for name in (
        "audio_policy_configuration", "primary_audio_policy_configuration",
        "r_submix_audio_policy_configuration", "bluetooth_audio_policy_configuration_7_0",
        "audio_policy_volumes", "default_volume_tables", "audio_effects")]
    package("audiohal", vendor, "/bin/hw/android.hardware.audio.service", plugins=[
        "hw/android.hardware.audio@7.1-impl.ranchu.so",
        "hw/android.hardware.audio.legacy@7.1-impl.ranchu.so",
        "hw/android.hardware.audio.effect@7.0-impl.so",
        "hw/audio.primary.default.so", "hw/audio.r_submix.default.so",
    ], data_files=audio_config)
    package("camhal", vendor, "/bin/hw/android.hardware.camera.provider.ranchu",
            plugins=["libhardware.so", "libGLESv1_CM.so"])
    for service in ("mediametrics", "mediaserver", "cameraserver"):
        package(service, system, "/system/bin/" + service,
                [work / "android-image/os.statsd.apex.img", work / "android-image/i18n.apex.img"])
    package("audio", system, "/system/bin/audioserver", [work / "android-image/i18n.apex.img"],
            plugins=["libaudiohal@7.1.so", "libaudiopolicymanagerdefault.so", "libaudiopolicyenginedefault.so"],
            data_files=audio_config)
    package("lmkd", system, "/system/bin/lmkd")
    package("gatekeeperd", system, "/system/bin/gatekeeperd")
    # SDK同梱のソフトウェアKeyMintと、そのHALを利用する配布版keystore2。
    package("keymint", vendor, "/bin/hw/android.hardware.security.keymint-service")
    package("keystore", system, "/system/bin/keystore2", [work / "android-image/i18n.apex.img"],
            data_files=[(system, "/system/etc/selinux/plat_keystore2_key_contexts"),
                        (vendor, "/etc/selinux/vendor_keystore2_key_contexts")])
    (work / "keystore.dirs").write_text("data/misc/keystore\n")
    for interface in ("keymint", "secureclock", "sharedsecret"):
        path = f"/etc/vintf/manifest/android.hardware.security.{interface}-service.xml"
        add(archive, "vendor" + path, read(vendor, path))
    # Emulator付属のAIDL HALを使う。認証情報はTask内の揮発性ディレクトリだけに置く。
    gk = work / "android-image/gatekeeper.img"
    with zipfile.ZipFile(io.BytesIO(read(vendor, "/apex/com.android.hardware.gatekeeper.nonsecure.apex"))) as apex:
        gk.write_bytes(apex.read("apex_payload.img"))
    hal = "android.hardware.gatekeeper-service.nonsecure"
    package("gatekeeper", gk, "/bin/hw/" + hal, [gk, vendor])
    for name in (hal, "android.hardware.security.sharedsecret-gatekeeper"):
        path = "/etc/vintf/" + name + ".xml"
        add(archive, "vendor/etc/vintf/manifest/" + name + ".xml", read(gk, path))
    (work / "gatekeeper.dirs").write_text("data/misc/gatekeeper\n")
    # ユーザー解除時にvold自身が各親の下に0.newを作り、準備後に0へ改名する。
    (work / "vold.dirs").write_text(
        # voldがユーザー領域を準備するマウント先。アプリのRAM領域とは別に持つ。
        "data/misc/vold/mnt/runtime/default\n"
        "data/misc/vold/mnt/runtime/read\n"
        "data/misc/vold/mnt/runtime/write\n"
        "data/misc/vold/mnt/runtime/full\n"
        "data/misc/vold/mnt/user\n"
        "data/misc/vold/mnt/installer\n"
        "data/misc/vold/mnt/pass_through\n"
        "data/misc/vold/mnt/androidwritable\n"
        "data/media/0\ndata/misc/vold\ndata/system/users\ndata/misc/user\n"
        "data/misc/profiles/cur\ndata/misc/apexdata\n"
        "data/system_ce\ndata/misc_ce\ndata/user\ndata/data\ndata/vendor_ce\n"
        "data/system_de\ndata/misc_de\ndata/user_de\ndata/vendor_de\n")
    package("vold", system, "/system/bin/vold", data_files=[
        (system, "/system/bin/vold_prepare_subdirs"),
        (system, "/system/etc/selinux/plat_file_contexts"),
        (vendor, "/etc/selinux/vendor_file_contexts")])
    # /dataはTaskごとのRAM領域。ranchu用の論理ブロックデバイスは存在しない。
    with tarfile.open(work / "vold.tar", "a") as vold:
        add(vold, "vendor/etc/fstab.virtio", b"tmpfs /data tmpfs nosuid,nodev defaults\n")
    package('installd', system, '/system/bin/installd')
    package('sensors', vendor, '/bin/hw/android.hardware.sensors-service.multihal')
    path = '/etc/vintf/manifest/android.hardware.sensors-multihal.xml'
    add(archive, 'vendor' + path, read(vendor, path))
    with tarfile.open(work / 'vintf.tar') as base:
        for entry in base:
            archive.addfile(entry, base.extractfile(entry))
    for name in ('hwc3.xml', 'android.hardware.graphics.gralloc.ranchu.xml',
                 'android.hardware.camera.provider.ranchu.xml'):
        path = '/etc/vintf/manifest/' + name
        data = read(vendor, path)
        if 'gralloc' in name:
            data = data.replace(b'@5.0/ranchu', b'@5.0/virtio')
        add(archive, 'vendor' + path, data)

# 起動時の整合性検査にはservicemanagerと同じHAL宣言を渡す。
# SDKに含まれていても起動しないHALを追加で宣言しない。
with tarfile.open(work / "framework.tar", "a") as framework, tarfile.open(work / "display-vintf.tar") as device:
    for entry in device:
        if entry.name.startswith("vendor/etc/vintf/"):
            framework.addfile(entry, device.extractfile(entry))
    path = "/etc/vintf/compatibility_matrix.xml"
    add(framework, "vendor" + path, read(vendor, path))

# HIDLの一覧にはsystem_extのServiceManagerとvendorのHALが両方必要。
with tarfile.open(work / "hwsm.tar", "a") as hw:
    for path in ("/system/etc/vintf/manifest.xml", "/system/etc/vintf/manifest/android.system.suspend-service.xml", "/system/etc/selinux/plat_hwservice_contexts"):
        add(hw, path, read(system, path))
    for path in ("/etc/vintf/manifest.xml", "/etc/vintf/manifest/android.hardware.audio@7.1-impl.ranchu.xml"):
        add(hw, "vendor" + path, read(vendor, path))
