# android-comp

[capcomp](https://github.com/kamedaga/capcomp) 上で Android 16 (x86-64) の配布版バイナリを動作させるための互換モジュールおよびドライバ群である。
L4Re 上で Linux カーネルに依存せず、Android 固有の実行環境・Binder・プロセス起動・ネットワークを構成する。

## 構成

| コンポーネント | 役割 |
|---|---|
| `android-comp.so` | 制御ソケット、ログ、プロパティ、VFS / マウント、Zygote 通信、ネットワーク関連 syscall の拡張モジュール |
| [`binder-comp.so`](binder/README.md) | `/dev/binder`・`/dev/hwbinder`、トランザクションおよび FD 転送の拡張モジュール |
| `android-launcher` | 起動設定の実行、資格情報の発行、子 Task の生成・回収、Capability の配布 |
| [`scheduler-proxy`](capcomp/scheduler/README.md) | L4Re の Scheduler を中継し、スレッドの初期配置と動的負荷分散を行う独立 Task |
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
- `ANDROID_SYSTEM_IMAGE`・`ANDROID_VENDOR_IMAGE` で配布イメージ、`ANDROID_NDK_HOME` で NDK の場所を変更できる。`L4RE_ACTIVITY_CPUS`・`L4RE_ACTIVITY_RAM_MIB` で QEMU の CPU 数とメモリ量を変更できる。既定値は 6 vCPU、12 GiB。11 アプリを順に開いてバックグラウンドに残す試験では 10 GiB でメモリ不足が発生した。
- Launcher、サービス、ドライバ、ネットワーク Task と fork した子の CPU は [scheduler-proxy](capcomp/scheduler/README.md) が初回登録時に選ぶ。通常起動では 50 ms ごとに負荷を調べ、許可された CPU の範囲でスレッドを移動する。[負荷分散の評価](bench/scheduler/README.md) では動的移動の有無を比較できる。
- Zygote とその子は、展開済みの APK などをプロセスごとに最大 16 件、合計 96 MiB まで再利用する。`boot/system.lua` の `--file-cache-mib` で上限を調整できる。キャッシュの容量は事前に確保しない。
- `/data` は RAM 上にあり、QEMU 終了時に消える。

`boot/system.lua` から起動するサービスとその子プロセスの Android ログは、次の設定で切り替えられる。crash バッファと Fatal は常に全文を出力する。標準出力や別途起動する netd のログはこの設定の対象外。

| 実行例 | シリアルに出力する Android ログ |
|---|---|
| `make run` または `ANDROID_LOG=boot make run` | 起動・描画関連のタグと SystemServiceManager の警告以上。他のタグの警告やエラーも省略する |
| `ANDROID_LOG=compact make run` | 従来の簡略表示。Verbose・Debug を除き、複数行と反復を省略する |
| `ANDROID_LOG=full make run` | 全タグのテキストログを省略せずに表示する |

### ART の事前コンパイル（任意）

通常の起動には追加の準備は不要。事前コンパイルを試す場合は、`make android` の後、同じ SDK イメージの Android Emulator を起動し、`adb devices` で確認したシリアル番号を指定する。

```sh
python3 tools/prepare-art.py emulator-5580
ANDROID_ART_IMAGE=1 bash tools/run.sh
```

生成時に ABI、ビルドの fingerprint、dex2oat のクラスパスを照合する。エミュレータ上の `dex2oat64` を使い、L4Re 側の GC と低位アドレス範囲に合わせて `boot.art`、`boot.oat`、`boot.vdex` を生成する。生成先は `build/system/art/framework.tar`。起動時の展開とコピーを減らすため、各ファイルを非圧縮で 4 KiB 境界に配置する。元の圧縮アーカイブは残る。以後の起動にエミュレータや adb は不要で、元の `framework.tar` を更新したときは再生成する。

`ANDROID_ART_IMAGE=1` ではイメージを 0x40000000 に固定する。読み込みを調べる場合は `ANDROID_LOG=compact` を併用し、Zygote のログに `Could not create image space` が出ていないか確認する。

### 起動の確認と制約

シリアルログの `Displayed com.android.launcher3/.uioverrides.QuickstepLauncher` がホーム画面の表示を示す。ユーザー 0 の起動完了通知は `Finished processing BOOT_COMPLETED for u0` で確認できる。起動フェーズの `Starting phase 1000` は `ANDROID_LOG=compact` または `full` で確認できる。`FallbackHome` は起動中の一時画面。ホーム画面を上にスワイプするとアプリ一覧が開く。

[SDK イメージから取り込むアプリ](tools/android-framework.py) のうち、ホーム画面の一覧には Calendar、Camera、Clock、Contacts、Files、Gallery、Messaging、Phone、Search、Settings、WebView Browser Tester が並ぶ。SIM Toolkit（Stk.apk）も含むが、仮想 SIM がないため通信事業者のメニューは表示されない。

- WebView は [起動オプション](boot/webview-command-line) で V8 の JIT を無効にしている。実行可能ページへの書き込みを必要としない構成で、ART の設定とは独立している。初期画面の表示後もページの描画には制約がある。
- 起動時に VINTF がカーネルの SELinux ポリシーのバージョンを取得できず、Android System の警告が出る。`OK` を押すとホーム画面を操作できる。SELinux の互換処理は一部の属性とサービスアクセス判定に限定している。
- QEMU の外部 NIC は無効。ネットワーク試験は lwIP のループバックを使う。`netd` の通信量制限で使う `quota2` と、`epoll` FD を保持した状態での `iptables-restore` の再生成は未対応。
- カメラなどの一部のハードウェアサービスは起動しない。

## Android の Task Profile と優先度

[system.sh](tools/system.sh) が配布版の `cgroups.json` と `task_profiles.json` を取り出し、ゲストの libprocessgroup が各プロファイルの操作を決める。init を介さず起動する SurfaceFlinger には、配布版の rc に合わせて [サービス定義](boot/services.lua) で `HighPerformance`（cpu の foreground）と `SYS_NICE` 相当のスケジューリング権限を指定する。

- [task_profiles.cc](android/task_profiles.cc) が `/dev/cpuctl`、`/dev/cpuset`、`/dev/blkio` の `tasks` と `cgroup.procs` を扱う。前者は指定スレッド、後者はプロセス全体に適用する。所属はゲストの `/proc/<tid>/cgroup` で確認できる。
- [Launcher](launcher/policy.lua) は Zygote ごとに共有領域を作成する。system_server が書いた所属と nice の変更は、対象アプリの制御スレッドが次回の巡回で反映する。アプリには読み取り権限だけを渡す。
- [優先度の変換](include/scheduling.h) では cpu の所属を優先し、ルートなら cpuset を参照する。例えば top-app では nice に −6、foreground では −2、background では +10 を加えて時間片を選ぶ。通常の nice 0 は 3 ms。固定優先度を一律 2 に保ち、実効 nice に応じて 1〜6 ms の時間片を割り当てる。これらは本実装の設定値で、ゲストが設定した nice 自体は変わらない。
- CPU の選択は引き続き Scheduler Proxy が行う。cpuset による CPU 固定は行わない。FIFO と RR は許可されたタスクで優先度とポリシーを保持し、L4 の優先度上限内で時間片に変換する。Linux と同じリアルタイム実行順序は保証しない。
- blkio は所属、timer slack は設定値の読み書きと継承まで対応する。I/O 帯域制御、タイマーの集約、memory・freezer・uclamp の制御は未実装。

[Binder の通信先と優先度継承](binder/README.md) も同じ変換を使う。

## ライセンス

[MIT ライセンス](LICENSE)。外部コンポーネントの表記は [THIRD_PARTY_NOTICES](THIRD_PARTY_NOTICES) を参照。Android の試験用イメージおよび抽出したバイナリは本リポジトリに含めない。
