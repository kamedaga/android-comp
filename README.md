# android-comp

Android 固有の Socket・VFS、起動と資格情報、INET・BPF・cgroup・xtables を `android-comp.so`、Binder を `binder-comp.so` に分けています。どちらもGit submodule として固定した [capcomp](https://github.com/kamedaga/capcomp) の Linux 互換層と組み合わせてロードできます。

## ビルドと試験

### 初回の準備

`git clone --recurse-submodules` で取得します。通常の clone やブランチの切り替え後は、リポジトリ直下で以下を実行します。

```sh
git submodule update --init --recursive
make -C capcomp l4re-build
make
make check
```

ホストの依存パッケージは [capcomp のビルド手順](https://github.com/kamedaga/capcomp#ビルドと実行) を参照してください。試験には Linux UAPI ヘッダ `linux/android/binder.h` と `musl-gcc` が必要です。`musl-gcc` がない場合は `make -C capcomp musl` で導入できます。構築済みの Fiasco、L4Re を使う場合は、`make -C capcomp l4re-build` の代わりに `L4RE_LAB_DIR` に構築先の絶対パスを指定します。既定は `capcomp/l4re/` です。

### capcomp のバージョン管理

`android-comp` は `capcomp/` のコミットを記録します。通常のビルドではその版を使います。別の作業ツリーと組み合わせる場合は `make CAPCOMP_DIR=../capcomp check` のように指定してください。依存先を更新する場合は、capcomp 側に公開済みのコミットをチェックアウトして試験を行い、`git add capcomp` で参照の変更を記録します。

[make](Makefile) は `build/` に以下の5つを揃えます。

| ファイル | 役割 |
|---|---|
| `android-launcher` | 起動設定の実行、資格情報の発行、子 Task の生成と回収、Capability 配布 |
| `capcomp-runtime` | モジュールのロード、シンボル解決、初期化 |
| `linux-comp.so` | Linux ELF の実行、syscall、ファイル記述と FD 表、Capability の転送 |
| `android-comp.so` | 制御ソケット、ログ、プロパティ、Zygote 通信、Android のファイル配置、ネットワーク関連の syscall |
| `binder-comp.so` | Binder デバイス、トランザクション、オブジェクト参照、資格情報 |

`make launcher` で Launcher 単体をビルドできます。Android SDK、lwIP、uBPF のビルドは不要です。

各 Task に渡すモジュールを起動設定で選びます。Linux が先頭の実行エントリを提供します。追加モジュールは Linux の C++ ヘッダを共有し、公開された関数を直接呼びます。

| 設定 | comp_module | comp_module2 | comp_module3 |
|---|---|---|---|
| capcomp の Linux 単独試験 | Linux | | |
| [Binder 試験](tests/binder.cfg) | Linux | Binder | |
| [Android 試験](tests/android.cfg) の writer・legacy | Linux | Android | |
| 同 reader・app | Linux | Android | Binder |

## ネットワークを含む構成

```sh
make network
make check-network
```

`make network` は [android-network](network/) と [android-launcher](launcher/) を独立した L4Re Task として、試験用の `android-net-client` とともに `build/` へ出力します。`make check-network` は互換ライブラリもビルドし、2構成を QEMU で起動します。`make check` は Binder、Android、Launcher の試験を実行し、SDK は不要です。

[SDK からの抽出](tools/network_image.py) には Android SDK の `system-images;android-36;default;x86_64` revision 2、debugfs、readelf、dd、Python 3 が必要です。`ANDROID_SYSTEM_IMAGE` に system.img のパスを指定できます。未指定時は `ANDROID_HOME`、`ANDROID_SDK_ROOT`、このワークスペースの `../Android/Sdk`、`~/Android/Sdk` の順で SDK を探します。展開先は `build/android/` です。展開済みの一式を使う場合は `ANDROID_NETWORK_DIR` で指定します。

[ビルドスクリプト](tools/network.sh) は xxd と sha256sum を使い、配布版の `netd.o` と `clatd.o` をハッシュ照合して組み込みます。初回はキャッシュにない uBPF を curl で取得します。uBPF と L4Re 同梱の lwIP は静的にリンクします。

| 実装 | 担当 |
|---|---|
| [android-comp.so](android/) | INET の FD と RPC、BPF syscall、bpffs と cgroup の仮想ファイル、xtables のテーブル操作 |
| [android-network](network/) | lwIP のソケットとループバック、BPF マップと pin、配布版プログラムの照合と uBPF による実行 |
| [android-launcher](launcher/) | Task の資格情報、cgroup 所属と移動権限、グループごとの BPF フック、通信相手の紹介 |

[起動設定](launcher/android-network.lua) で Task が使える gate を指定します。共有 BPF マップの FD は fork で読み書きの権限を保ちます。FD の継承だけで子に bpffs の検索権限は渡りません。INET ソケットと `/sys/fs/cgroup` 配下の FD は fork で実体を継承できません。`/proc/<pid>/cgroup` は Launcher から取得した所属情報を Linux 側で open ごとに固定し、通常の procfs ファイルと同じ方法で継承します。

### ネットワーク試験の範囲

- `NETWORK_CASES=netd make check-network` は cgroup 作成・移動・回収、`/proc/self/cgroup` の属性・位置指定読み取り、相対パス、BPF 設定ファイルの種別と公開済みファイルの列挙、BPF の attach・query・detach とマップ更新、読取専用 FD の dup・fork、UID 別の通信可否を確認します。TCP/IPv4 は poll、UDP/IPv6 は epoll で受信を待ちます。ログは `build/netd.log` です。
- `NETWORK_CASES=android_network make check-network` は配布版 netbpfload と bpfloader の終了、netd の初期化、iptables のチェーン作成、socket 作成と bind のフック、ブロック対象ポートの拒否を確認します。ログは `build/android_network.log` です。

両試験は NIC なしのループバック構成で、ServiceManager や Android 全体は起動しません。xtables は設定の保持と照会を扱い、lwIP のパケットにはルールを適用しません。使用できる BPF プログラムは照合済みの配布物に限ります。ソケットの RPC は1回320バイトまでで、レベルトリガーの epoll に対応します。

配布版のログには Linux 6.1.0 のバージョン警告、ネットワーク用の構成に含めていない timeInState.bpf、未実装の一部の /proc/sys/net、psched、dummy0、rt_tables に関するエラーが残ります。

## Android の処理を追う

[android.cc](android/android.cc) に syscall の登録をまとめています。パスと接続先に応じて `open`、`openat`、`statfs`、`connect` の処理を選びます。マウント関連の処理は `unshare`、`mount`、`symlink`、`symlinkat` が対象です。

### Launcher と子プロセス

[launcher.lua](launcher/launcher.lua) がゲストの起動引数を組み立てます。生成要求を受ける親には `service` を使い、終了通知で登録を解除します。親の終了を主スレッドで `wait()` すると、同じスレッドが生成要求を処理できません。

| 処理 | 実装 |
|---|---|
| 初期 ROM と配布版サービスの公開ファイル | [files.lua](launcher/files.lua) |
| モジュール、生成権限、子に配る Capability の選択と権限指定 | [policy.lua](launcher/policy.lua) |
| Task 登録、ID 確定、Binder 資格情報の発行 | [credentials.cc](launcher/credentials.cc) |
| 起動予約、プロファイル照合、子 Task への直接配置と回収 | [spawn.cc](launcher/spawn.cc) |
| cgroup 所属と BPF フック | [cgroup.cc](launcher/cgroup.cc) |
| Lua への関数登録と設定ファイルの切り出し | [lua_bindings.cc](launcher/lua_bindings.cc) |

起動時に Launcher が受け取る Lua ファイルは `launcher.lua`、`policy.lua`、`files.lua` と各構成のエントリです。ゲストに渡す初期 ROM には Runtime と対象 ELF だけを置きます。[試験用の役割](tests/cases.lua) と [固定の Binder 委譲](tests/delegation.lua) は試験側に置いています。

[identity.cc](android/identity.cc) は初期 PID と UID を Launcher から取得します。子の資格情報を確定するまでの間、対象 PID と割り当て UID、GID 確定の有無を保持します。対象の子では `setresgid`、`setresuid` の順に、Linux 側の検査、Launcher の承認、Linux 側への反映を行います。通常のプロセスと確定後の子は Linux の ID 変更処理を使います。

[spawn.cc](android/spawn.cc) は `zygote_spawn` がある場合に Launcher へ子 Task の作成を依頼します。Linux の PID と Launcher が割り当てた owner は別々に管理します。子が起動できなかった場合も owner を使って `reap` を呼びます。

Launcher が直接配置した Capability については、[生成応答](include/credentials.h) で名前とスロットを返します。互換層は応答を検査して子の初期環境に登録し、親の名前付き Capability を追加で継承しません。実行モジュールと fork に必要な状態の転送は Linux 側が担当します。

| 子の種類 | `CAP_BLOCK_SUSPEND` | 起動時の扱い |
|---|---|---|
| 通常の fork | 継承 | Linux と各モジュールの既定設定 |
| 固定 UID の子 | 継承しない | 親と共有するメモリ・公開ファイル等を明示し、子専用の Launcher 窓口を発行 |
| Zygote 初回の system_server | 継承 | 更新用プロパティ領域、アプリの予約窓口、Zygote への接続権限を受領 |
| 予約済みアプリ | 継承しない | 専用のメモリ、一時領域と公開ファイルを受け取り、予約と応答 PID の照合を待つ |

### 起動引数と Socket・VFS

[launch.cc](android/launch.cc) が起動引数を解釈します。旧 Launcher の `--zygote-sockets` は `zygote` と `usap_pool_primary`、`--netd-sockets` は `dnsproxyd` と `fwmarkd`、`--seqpacket-socket NAME` は指定名の制御ソケットを用意します。いずれも次の環境変数指定と同じ作成処理を使います。

- [sockets.cc](android/sockets.cc) は接続先を選びます。起動引数に `--env CAPCOMP_SOCKET=stream:zygote` を渡すと、bind 済み FD を `ANDROID_SOCKET_zygote` としてゲストに渡します。複数指定でき、型は `stream`、`seqpacket`、`dgram` です。指定はゲスト環境から取り除きます。`lmkd` は `lmkd_sockets` があれば専用の名前空間を使います。
- [logd.cc](android/logd.cc) は `android_log` がある場合に接続した `/dev/socket/logdw` のパケットを Vcon に出力します。`--compact-log` または `--env CAPCOMP_COMPACT_LOG=1` でデバッグ出力や重複を抑えます。この設定は fork 後も有効です。
- [properties.cc](android/properties.cc) は Bionic の単一ファイル形式を扱います。`prop_writer` は 128 KiB の領域を初期化し、`prop_update` は初期化済みの領域を更新します。いずれかの権限がある Task が `/dev/socket/property_service` の要求をローカルで処理します。読者には `linux_files` の `/dev/__properties__` を読み取り専用で公開し、更新側の `prop_notify0` 以降に対応するセマフォを `prop_changed` に渡します。
- [zygote.cc](android/zygote.cc) は `app_issuer` がある場合に、実際に送受信した範囲から起動要求と応答を組み立てます。Launcher の RPC 定義は [include/credentials.h](include/credentials.h) で Binder と共有します。
- [vfs.cc](android/vfs.cc) と [selinux.cc](android/selinux.cc) は SELinux の固定規則照会、ラベルの扱いを実装します。`/data` は `data.dirs` の記載に従って Linux 側の RAM ディレクトリを設定します。`linux_dirs` で共有するのはディレクトリ名と属性です。
- [mounts.cc](android/mounts.cc) は `/storage` の bind mount を扱います。Launcher が UID を割り当てた子では、ID の切り替え前に `unshare(CLONE_NEWNS)` して、アプリ用の tmpfs、`/data/user/0` から `/data/data` へのシンボリックリンク、`/data_mirror` 配下の DE・CE 領域の bind mount を作成できます。DE・CE は独立した RAM 領域で、実際の暗号化は行いません。

## Binder の FD の受け渡し

Binder はコンストラクタで `/dev/binder` と `/dev/hwbinder` を登録します。

[トランザクション処理](binder/binder_ipc.cc) が Parcel のオブジェクトと FD 配列を解釈します。Linux 側で FD を Capability に変換し、相手の Task でファイル記述を復元します。受信時は全 FD の空き番号を確保し、受信バッファへの格納に成功してから CLOEXEC 付きで登録します。

通常の `BINDER_TYPE_FD` は受信者が閉じます。`BINDER_TYPE_FDA` は受信バッファに紐付き、`BC_FREE_BUFFER` で回収します。回収時は登録先の FD 表と世代番号を照合します。

## 試験範囲

### 起動・資格情報・Socket・VFS

[静的 musl ゲスト](tests/android-linux.c) を4つの役割で動かし、[試験用 Launcher](tests/launcher/main.cc) で起動資格情報と Zygote の予約・確定を検査します。結果は [試験スクリプト](tests/check_android.py) が照合し、シリアル出力は `build/android.log` に残ります。

- 分割された Zygote 要求と応答、通常の abstract socket、ログ出力と切断、プロパティ応答の dup 後の部分読み取りを確認します。
- 別 Task でプロパティを更新し、親と fork 後の子がそれぞれ共有領域の futex 待機から戻ることを確認します。子からは専用の名前空間で lmkd の試験ソケットに接続します。
- マウントの Task 間での分離と fork 継承、共有ディレクトリの xattr、SELinux の規則照会、3モジュール構成での Binder 登録を確認します。
- 旧 Launcher の引数で5個の制御ソケットが使えることと、引数・環境変数で指定したログ設定の fork 継承を確認します。
- 保存 ID での復帰と `CAP_BLOCK_SUSPEND` の変化を確認します。通常の fork と 予約済みアプリで継承規則を比較します。
- CLOEXEC のない Binder FD によって fork を失敗させ、子が wait の対象に残らず、Launcher の回収後に再試行できることを確認します。
- 予約済みアプリで資格情報が確定する前の Binder open が拒否されることを確認します。確定後は新たな fork が拒否されても pthread を作成でき、親の Binder 受信側で子の PID・UID を照合できることを検査します。
- 試験用 Launcher が子 Task を作成し、資格情報の切り替え順、tmpfs による既存ファイルの隠蔽、シンボリックリンク、DE・CE の所有者と隔離、子の回収を検査します。
- 別 Task と接続済みの Unix ストリームを保持して fork します。親が FD を閉じた後、子の接続先、双方向の `SCM_RIGHTS` と EOF を確認します。

通常の fork では制御ソケットの待受 gate とプロパティの書き込み権限は子に渡しません。

### Launcher の配布試験

[起動設定](tests/spawn.lua) は `android-launcher` 上で [静的 musl ゲスト](tests/launcher-linux.c) を2構成で実行します。固定 UID の子に対するファイル共有と再生成の拒否、Zygote の初回生成と予約済みアプリの分離を検査します。後者では両方を UID 1000 にして、公開ファイル、プロパティ更新、制御ソケットへの接続、サスペンド阻止の権限が異なることを確認します。[検査スクリプト](tests/check_launcher.py) は予約と承認、3つの子の ID 確定と回収を `build/launcher.log` で照合します。Android フレームワーク全体の起動はこの試験に含みません。

### Binder

[静的 musl のテストプログラム](tests/binder-linux.c) を5つの役割で実行します。出力と各 Task の終了状態を [試験スクリプト](tests/check_binder.py) で照合します。ログは `build/binder.log` に残ります。

- `denied` は資格情報のない open が EACCES になることを確認します。
- `fork` は子でデバイスが再登録され、親の資格情報は渡らず、親の接続が引き続き使えることを確認します。
- `manager`、`owner`、`delegated` は別 Task として動き、RPC、ネスト、oneway の順序、スレッドプール、死亡通知、poll と epoll、共有メモリ、FD 転送と番号再利用を確認します。

Binder 単独の試験では固定の資格情報用 gate を使います。上記の `app` 試験では試験用 Launcher が Binder の資格情報を動的に発行します。実機 HAL と Android フレームワークとの統合は検証範囲外です。

## ライセンス

本プロジェクトのコードは [MIT ライセンス](LICENSE) です。外部のソースとライセンスは [THIRD_PARTY_NOTICES](THIRD_PARTY_NOTICES) に記載しています。Android の試験用イメージと抽出したバイナリはリポジトリに含めません。
