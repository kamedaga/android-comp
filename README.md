# android-comp

[capcomp](https://github.com/kamedaga/capcomp) 上で Android 16 (x86-64) の配布版バイナリを動作させるための互換モジュールおよびドライバ群である。
L4Re 上で Linux カーネルに依存せず、Android 固有の実行環境・Binder・プロセス起動・ネットワークを構成する。

## 構成

| コンポーネント | 役割 |
|---|---|
| `android-comp.so` | 制御ソケット、ログ、プロパティ、VFS / マウント、Zygote 通信、ネットワーク関連 syscall の拡張モジュール |
| `binder-comp.so` | `/dev/binder`・`/dev/hwbinder`、トランザクションおよび FD 転送の拡張モジュール |
| `android-launcher` | 起動設定の実行、資格情報の発行、子 Task の生成・回収、Capability の配布 |
| `android-network` | lwIP と uBPF を用いた独立 Task ベースのネットワークサービス |
| `android-gpu`・`android-input` | `drivers/` にあるネイティブ Task。VirtIO GPU、タブレット、キーボードを制御 |
| `gralloc`・`mapper.virtio.so` | `drivers/gralloc/` にある Android 向けグラフィックスアロケータと Mapper |
| `capcomp` (submodule) | 静的ローダー `capcomp-runtime` および Linux 互換層 `linux-comp.so` |

Task ごとに `linux-comp.so`・`android-comp.so`・`binder-comp.so` の組み合わせを起動設定で選択できる。

## ビルドと実行

```sh
git clone --recurse-submodules https://github.com/kamedaga/android-comp.git
cd android-comp
make -C capcomp l4re-build
make
make check
```

| コマンド | 内容 |
|---|---|
| `make` | `android-launcher`、`capcomp-runtime`、`linux-comp.so`、`android-comp.so`、`binder-comp.so` を `build/` に生成 |
| `make launcher` | `android-launcher` 単体をビルド |
| `make check` | Binder・Android・Launcher の試験を実行（Android SDK 不要） |
| `make network` | `android-network` をビルド（Android 16 x86-64 SDK イメージが必要） |
| `make check-network` | `netd` および `android_network` のネットワーク試験を実行 |

- ホストの依存パッケージは [capcomp のビルド手順](https://github.com/kamedaga/capcomp#ビルドと実行) を参照。試験には `linux/android/binder.h` と `musl-gcc` が必要（`make -C capcomp musl` で導入可）。
- 構築済みの L4Re 環境は `L4RE_LAB_DIR`、別の `capcomp` 作業ツリーは `CAPCOMP_DIR`、QEMU のソフトウェア実行は `L4RE_ACCEL=tcg` で指定する。
- `make network` / `make check-network` は Android SDK の `system-images;android-36;default;x86_64`（rev.2）を使用する（`ANDROID_SYSTEM_IMAGE` または展開済みディレクトリの `ANDROID_NETWORK_DIR` で指定可、`debugfs`・`xxd` が必要）。

## Android 16 を起動する

上記の L4Re 環境に加え、Android SDK の `system-images;android-36;default;x86_64`（rev.2）と `ndk;29.0.14206865` を用意する。ホストでは KVM、GTK・OpenGL・VirGL 対応の QEMU、`debugfs`、`xxd`、`unzip`、`xz`、`pkg-config`、Ninja、Python の venv と pip を使用する。

```sh
export ANDROID_HOME="$HOME/Android/Sdk"
make run
```

`make android` でビルドのみ、`bash tools/run.sh` でビルド済みの構成を再起動できる。初回は SDK の system.img・vendor.img から必要なファイルを抽出し、Mesa 25.1.9 と libdrm 2.4.124 を NDK でビルドする。抽出物は `build/system/`、描画ライブラリは `build/graphics/` に置く。配布版の実行ファイル・JAR・APK を使い、プロパティ、VINTF 設定、サービスの起動順と各 Task に公開するファイルをこの構成に合わせている。

- `boot/android.cfg` が Io、GPU、入力、Launcher を起動する。`boot/services.lua` にサービス一覧、`boot/system-files.lua` に各サービスの名前空間、`boot/system.lua` に起動引数と Capability の配布を定義している。
- `ANDROID_SYSTEM_IMAGE`・`ANDROID_VENDOR_IMAGE` で配布イメージ、`ANDROID_NDK_HOME` で NDK の場所を変更できる。`L4RE_ACTIVITY_CPUS`・`L4RE_ACTIVITY_RAM_MIB` で QEMU の CPU 数とメモリ量を変更できる。既定値は 6 vCPU、10 GiB。
- シリアルログは既定で簡略表示される。`ANDROID_LOG=full make run` で詳細を確認できる。`/data` は RAM 上にあり、QEMU 終了時に消える。

### 起動の確認と制約

シリアルログの `Starting phase 1000` が起動完了、`Displayed com.android.launcher3/.uioverrides.QuickstepLauncher` がホーム画面の表示を示す。`FallbackHome` は起動中の一時画面。ホーム画面を上にスワイプするとアプリ一覧が開く。

- 起動時に VINTF がカーネルの SELinux ポリシーのバージョンを取得できず、Android System の警告が出る。`OK` を押すとホーム画面を操作できる。SELinux の互換処理は一部の属性とサービスアクセス判定に限定している。
- QEMU の外部 NIC は無効。ネットワーク試験は lwIP のループバックを使う。`netd` の通信量制限で使う `quota2` と、`epoll` FD を保持した状態での `iptables-restore` の再生成は未対応。
- カメラなどの一部のハードウェアサービスは起動しない。

## ライセンス

[MIT ライセンス](LICENSE)。外部コンポーネントの表記は [THIRD_PARTY_NOTICES](THIRD_PARTY_NOTICES) を参照。Android の試験用イメージおよび抽出したバイナリは本リポジトリに含めない。
