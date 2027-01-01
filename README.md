android-comp
=============
android-comp は、L4Re 上で Android 16 を動作させるための互換モジュールとデバイスドライバ群である。
Android SDK の x86-64 向けシステムイメージに含まれるバイナリを使用し、Linux カーネルなしで Android を起動する。

FiascoDroid
=============
FiascoDroid では、Android フレームワークやアプリを個別に移植せず、Linux カーネルが担う処理を各プロセス内の互換層と独立した L4Re サービスに分けて実装する。

* [capcomp](https://github.com/kamedaga/capcomp/tree/main) は、Linux 向けの実行ファイルを L4Re 上で動作させるためのバイナリ互換層である。
* android-comp は、capcomp を拡張し、Android のシステムサービスを起動する。Binder によるプロセス間通信や画面描画、入力処理も本リポジトリで実装する。
* [portable-f2fs](https://github.com/kamedaga/portable-f2fs/tree/main) は、Fuchsia の F2FS 実装をベースにしたファイルシステムライブラリである。FiascoDroid では Android の `/data` 領域の永続化に使用する。

動作実績
=============
QEMU/KVM 上で Android 16 の起動から Launcher3 によるホーム画面の表示までを確認した。
設定、カレンダー、時計、ファイルなどの標準アプリについても、起動と画面表示を確認した。

ビルドと実行
=============
事前準備
-------------
* x86-64 Linux、KVM、GTK・OpenGL・VirGL 対応の QEMU を使用する。
* Android SDK の `system-images;android-36;default;x86_64`（rev.2）と `ndk;29.0.14206865` を用意する。
* capcomp をサブモジュールとして取得し、portable-f2fs を android-comp と同じ階層に配置する。
> $ git clone --recurse-submodules https://github.com/kamedaga/android-comp.git
>
> $ git clone https://github.com/kamedaga/portable-f2fs.git
>
> $ cd android-comp

Android 16 の起動
-------------
* L4Re のビルド
> $ make -C capcomp l4re-build

* Android SDK のパスを指定し、FiascoDroid をビルドして起動
> $ export ANDROID_HOME="$HOME/Android/Sdk"
>
> $ make run

通常起動では `$L4RE_LAB_DIR/build/rcu-ipi/kernel/fiasco`（`CONFIG_RCU_IPI=y`）を優先する。
未ビルドで `patches/rcu-ipi-26.09.0/build.sh` がある場合は初回にビルドする。
改変版もビルドスクリプトもない環境では、警告を表示して標準版を使用する。
`L4RE_LAB_DIR` の既定値は `capcomp/l4re`。別のカーネルを使う場合は `FIASCO_DIR` に `fiasco` のあるディレクトリを指定する。

* 標準版で起動
> $ FIASCO_DIR="${L4RE_LAB_DIR:-$PWD/capcomp/l4re}/build/fiasco-amd64" make run

ネットワーク用の Rust 1.97.1 と rust-src は、初回ビルド時に L4Re のビルドディレクトリへ取得する。
標準ライブラリの L4Re 対応はその作業コピーに適用する。KVM では RDRAND 対応の CPU を使用する。

初回起動時に f2fs-tools を使用して `build/userdata.img` を作成する。次回以降は同じイメージを使用する。

ART イメージの事前生成
-------------
同じ SDK ビルドの x86_64 Emulator を起動しておく。初回のビルド後、次のコマンドで
Boot image、SystemServer、起動用アプリのコンパイル結果と、残りの同梱 APK の検証結果を生成する。
`emulator-5554` は `adb devices` に表示されるシリアル番号に合わせる。

> $ export PATH="$ANDROID_HOME/platform-tools:$PATH"
>
> $ python3 tools/prepare-art.py emulator-5554
>
> $ python3 tests/check_art.py
>
> $ make run

`build/system/art/framework.tar` が元の `framework.tar` より新しければ起動時に自動で使う。
`ANDROID_ART_IMAGE=0` で無効化できる。`ANDROID_ART_IMAGE=1` を指定すると未生成・期限切れの場合に起動を中止する。
追加した APK や事前生成物と一致しない DEX は Android 側で検証する。

Zygote の PID と TID
---------------------
Zygote とその子孫では、Launcher が PID と TID を共通の番号空間から発行する。
起動時の固定 PID 用に 1〜127 を空け、128 以上の登録済み固定 PID も飛ばす。
Launcher と capcomp は同じ [巡回式の採番処理](capcomp/include/id_allocator.h) を使う。まず 32768 未満の空き番号を探し、すべて使用中なら範囲を広げる。最大番号は 4194303。

新しい L4 Task の PID は親の Launcher 窓口で予約し、対応する `spawn` で一度だけ子に移す。
同じ Task 内で作ったプロセスとスレッドの番号もその Task の窓口で管理する。スレッドは終了時、子プロセスは回収時に番号を返す。
Linux の親子関係と終了状態は親の `Child_task` に保持する。
Zygote を経由せず通常の Linux の `fork` を使うサービスは、起点 Task の `Process_index` から採番する。
プロセスグループとセッションは起点 Task の [Job_control](capcomp/linux/syscalls/job_control.cc) が管理する。Android では Linux シェル用の `linux_tty` を渡さないため、端末の入力キューや termios は作成されない。

プロセス情報と Task Profiles
------------------------------
Zygote が公開する読み取り専用の [プロセス情報](capcomp/linux/syscalls/process_snapshot.h) を `/proc` から参照できる。[Task Profiles](android/task_profiles.cc) は `published_process` を呼び、指定した PID・TID に対応する [Process_view](capcomp/include/process_ids.h) を一件ずつ取得する。アプリの `setresgid` と `setresuid` が成功すると、他の Task が開く `/proc/<pid>/status` でも変更後の値が読める。

system_server は優先度や cgroup を変更する前に、対象の PID・TID と所属プロセスの生存状態を確認する。`tasks` と優先度変更は指定したスレッドに、`cgroup.procs` は TID を指定した場合も所属プロセス全体に適用する。Zygote 自身、未発行の番号、終了したプロセスやスレッドはリモート操作の対象外となる。設定の書き込みには Launcher が system_server に渡す `profile_writer` が必要になる。

プロファイル表は ID ごとの設定と発行世代を保持する。設定対象が増えると使用するページだけを確保する。読み手は現在の発行世代と一致する設定だけを反映するため、同じ PID・TID を後から取得しても以前の優先度や cgroup 設定を引き継がない。

共有オブジェクトの回収
-----------------------
Android 起動時の `RLIMIT_NOFILE` のソフト制限は 32,768。Binder はハンドル、オブジェクト、チャネルを使用時に確保する。転送するオブジェクトと FD の数は 1 MiB 以内の parcel の内容に応じて決まる。

Zygote が生成した L4 Task の停止時には、capcomp がその子へ継承した端点と待機表だけを回収する。Binder の parcel とチャネル経由で受け取る FD の寿命は各オブジェクトが管理する。独立した Task 間でも、受信した pipe の参照は pipe 自身が発行する番号で識別する。詳細は [capcomp の共有オブジェクトの寿命](capcomp/README.md#共有オブジェクトの寿命) を参照。

Zygote 配下のシグナル配送
---------------------------
Launcher は最初の system_server 用プロファイルに限って `Spawn_reply::signal_manager` を設定する。Zygote はこの応答に従って、プロセスごとに [capcomp のシグナル配送用 gate](capcomp/linux/syscalls/signal_route.cc) を渡す。system_server は同じプロセスファミリー内の全プロセスに送信できる。この管理権限は通常の fork には継承されない。

アプリごとの配送範囲は spawn 時に分かれる。アプリからは自分、通常の Linux の fork などで同じ範囲を継承したプロセス、自分で生成した直接の子に送信できる。起動時に Launcher が指定した UID を送信元として使い、`setresuid` の前後で権限は変わらない。同じ UID の別アプリや system_server に対する権限は付かない。シグナル 0 の照会やグループ宛ての送信にも同じ制限がかかる。

Virtio ドライバ
----------------
GPU、ネットワーク、[ストレージ](storage/README.md) は [split virtqueue](drivers/split_ring.h) の配置を共有する。
各ドライバはデバイスが提示したキュー長を読み、記述子や転送領域を確保する。
virtio-net の受信・送信キューは個別の長さを持ち、フレーム用の領域は MTU に合わせる。

[GPU サーバー](drivers/gpu/server.cc) はセッション内の GEM ハンドルとデバイス全体の VirGL リソース ID を対応付ける。
DMA プールは必要に応じて 32 MiB 単位で追加する。共有画像の取り込みには画像ごとの gate が必要で、
全画像の RGBA データに対する予算は 512 MiB。最後の参照がなくなった画像は表示中のものを除いて再利用できる。

ネットワーク
-------------
`android-network` は virtio-net と [Fuchxia の Netstack3](https://github.com/metaphorics/fuchsia-standalone) を同じ L4Re Task で実行する。
`android-comp.so` はソケットごとに送受信用の共有領域を確保し、読み書き可能になったことを IRQ で受け取る。
Launcher は接続元の UID と cgroup を管理する。ネットワーク Task は Netstack3 のソケットと Android の BPF プログラムを関連付ける。

QEMU の user networking に接続し、Android の Ethernet サービスと NetworkStack が DHCP、経路、DNS を設定する。
接続確認のログは `ANDROID_LOG=full` で表示できる。ホストのループバック上のサービスにはゲストから `10.0.2.2` で接続できる。

* x86_64 の単体 APK を試す場合は、専用のデータディスクを指定する。
> $ ANDROID_DATA_IMAGE="$PWD/build/test-userdata.img" ANDROID_TEST_APK=/path/to/app.apk make run

指定した APK と x86_64 の共有ライブラリを起動用アーカイブのコピーに収録する。
インストール先は非特権の `/product/app/TestApk` である。元の APK と通常の起動用アーカイブは変更しない。

テスト方法
=============
* Android 互換層、Binder、ランチャーのテスト
> $ make check

* GPU のバッファ転送、割当枠の枯渇と SIGKILL 後の再利用（KVM、GTK の OpenGL 表示、DRM の開発用ヘッダーが必要）
> $ make check-gpu

* ストレージの読み書き、ロック所有者の異常終了とクラッシュ復旧
> $ make check-storage

* Netstack3 の仮想リンクと virtio-net 経由の TCP・UDP 通信
> $ make check-netstack

* Android の netbpfload、netd、BPF 配列の割当失敗と再確保、経路設定、UID 制御と送受信カウンタ
> $ make check-network

* Android System WebView の JavaScript 実行と HTTPS 読み込み（JDK、Android SDK Platform、Build Tools、zip が必要）
> $ ANDROID_PLATFORM=android-37.2 ANDROID_BUILD_TOOLS=36.0.0 bash tests/webview/build.sh
>
> $ ANDROID_LOG=full ANDROID_DATA_IMAGE="$PWD/build/webview/userdata.img" ANDROID_TEST_APK="$PWD/build/webview/probe.apk" make run

アプリ一覧から WebView Probe を開く。ローカル HTML の JavaScript で計算した値と、外部ページの配信元・タイトルを検査する。
描画準備が整うとログに `WebProbe: PASS about:blank`、`WebProbe: PASS https://example.org/` が順に出る。
外部ページの試験にはインターネット接続が必要。

ライセンス
=============
MIT ライセンス。外部コンポーネントのライセンスは THIRD_PARTY_NOTICES に記載している。
