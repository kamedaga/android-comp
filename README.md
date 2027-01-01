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

* GPU のバッファ転送、マッピングの寿命と再利用（KVM、GTK の OpenGL 表示、DRM の開発用ヘッダーが必要）
> $ make check-gpu

* ストレージのテスト
> $ make check-storage

* Netstack3 の仮想リンクと virtio-net 経由の TCP・UDP 通信
> $ make check-netstack

* Android の netbpfload、netd、経路設定、UID 制御と送受信カウンタ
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
