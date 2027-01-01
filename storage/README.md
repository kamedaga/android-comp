# f2fs-storage

L4Re のネイティブ Task 内で virtio-blk と portable-f2fs を動かす。
[storage.io](storage.io) で公開した modern virtio-blk PCI デバイス 1 台を使い、
ディスク全体を F2FS としてマウントする。起動時の自動フォーマットは行わない。

マウントと必要な復旧を終えると `f2fs-storage ready` を表示し、ファイル操作の IPC を受け付ける。
[android-comp.so のクライアント](../android/storage.cc) がゲストの VFS と接続する。

## Android の /data

通常の `make run` では [起動スクリプト](../tools/run.sh) が
`build/userdata.img` を virtio-blk に接続する。別のファイルを使う場合は
`ANDROID_DATA_IMAGE` を指定する。ファイルがなければ [userdata.sh](../tools/userdata.sh)
が 4 GiB のスパースファイルを作り、`mkfs.f2fs` と `sload.f2fs` で初期ディレクトリを配置する。
既存イメージはそのまま開く。`ANDROID_STORAGE=ram` を指定するとディスクを使わない。

- Zygote、system_server、vold、installd、keystore2、gatekeeperd が
  `f2fs` を受け取り、ディスクのルートを `/data` として使う。
  ユーザー 0 の `/data/data` は `/data/user/0` と同じディレクトリを指す。
- Launcher は system_server からの生成要求に従い、通常のアプリに
  `app_storage` チャネルを渡す。[許可範囲](../include/app_storage.h) は
  `/data/user/0/<package>`、`/data/user_de/0/<package>` と以下の外部領域に限る。
  ストレージ Task がパスを検査する。isolated process と WebView Zygote には渡さない。
- 外部ストレージをマウントしたアプリは `/sdcard/Android/{data,media,obb}/<package>` を
  `/storage/emulated/0/Android/{data,media,obb}/<package>` からも開ける。
  ディスク上では `/media/0/Android` 以下に保存する。アプリ専用領域の外にある
  共有ディレクトリとマウント名前空間は RAM に残る。
- CE・DE のパス分離はファイルベース暗号化を実装するものではない。
  イメージにはアプリのデータが平文で残る。

## ビルド

[親ディレクトリの手順](../README.md#ビルドと実行) に従って L4Re をビルドし、
portable-f2fs のソースツリーを android-comp と同じ階層に置く。
別の場所にある場合は `PF2FS_DIR` にルートディレクトリを指定する。
以下は android-comp 直下で実行する。作業環境に `env-zcomp.sh` がある場合は
事前に `source ../env-zcomp.sh` でツールチェーンを有効にする。

```sh
make storage
make check-storage
```

`build/f2fs-storage` が Task 本体、`build/f2fs_storage.elf` が単体起動用イメージ。
Linux の FUSE と POSIX ファイルバックエンドはリンクしない。Android SDK は不要。

`make check-storage` は [capcomp の musl 環境](../README.md#ビルドと実行) も使う。
`build/f2fs_storage_vfs.elf` にはサービス本体、capcomp-runtime、linux-comp.so、
android-comp.so と [Linux ABI のテストプログラム](../tests/storage-linux.c) が入る。
試験は一時ディスクにファイルを作るため、この ELF を既存のデータディスクに接続しないこと。

## VFS からの接続

[storage.cfg](storage.cfg) の `vfs` 構成で、Ned は同じチャネルの受信側を
`f2fs-storage` に、送信側を各ゲストの `caps.f2fs` に渡す。ゲストには PCI や DMA の権限を渡さない。
ゲストのパス解決・FD 表・dup・close は capcomp を使い、ディスク上の inode と開いたファイルは
[サーバー](server.cc) が保持する。

- [IPC](protocol.h) の制御情報は UTCB、パス・ファイル内容・ディレクトリ項目は接続ごとの
  128 KiB Dataspace で渡す。ゲストの仮想アドレスは渡さない。
- サーバーはオンライン CPU ごとにワーカーを起動する。Factory を持つクライアントは
  ワーカー数を問い合わせ、各接続を必要時に作る。アプリは配布された専用チャネルを使う。
  接続ごとにファイルハンドルを管理し、別の接続からは参照できない。
  最後の FD と写像を閉じるとハンドルを解放する。Task 終了で失効した接続は同じワーカーの次の接続時に回収する。
- 通常ファイルの作成、読み書き、位置指定・ベクタ I/O、seek、truncate、fsync、属性変更、
  stat、statfs、ディレクトリ作成・列挙、rename、unlink に対応する。
  同一の open に由来する FD はファイル位置を共有し、pread・pwrite はその位置を変えない。
- fork と Binder で通常ファイルの FD を渡せる。受信側はファイル単位の Capability から
  専用の接続と転送用 Dataspace を取得する。元の FD の読み書きの権限とファイル位置、
  `flock` を引き継ぎ、改名や unlink 後も同じ inode を参照する。
  `O_PATH` の転送には対応しない。初回の委譲と同じ接続の I/O が競合すると
  `EAGAIN` が返る場合がある。
- `symlink(at)`、`readlink(at)` とリンク経由のパス解決に対応する。リンク先は
  そのまま保存し、参照時に相対パスまたは `/data` 内の絶対パスを最大 40 回たどる。
  マウント外やアプリの許可範囲外への参照は拒否する。パスとリンク先は各 255 バイトまで。
- `fcntl` のバイト範囲ロックと `flock` をサーバー側で管理する。
  `user.*`、SELinux ラベルと POSIX ACL の取得・設定・削除を行う。列挙対象は `user.*`。
  ACL の継承と権限判定を含む Linux の全アクセス制御は実装していない。
- 通常ファイルの `MAP_PRIVATE` は独立したコピーを使う。`MAP_SHARED` は同じ inode の
  重複区間に同じ Dataspace を渡し、`msync(MS_SYNC)`、`fsync`、写像解除で書き戻す。
  fork では共有写像ごとに独立した参照を渡す。FD を閉じてから fork し、親が先に
  `munmap` しても子の写像は残る。1 写像が 64 MiB を超える場合は複数の Dataspace に分けて連続したゲストアドレスに配置する。
  実行可能な写像は書き込み不可の
  `MAP_PRIVATE` に限定し、公開前に capcomp の命令検査を行う。
- ART の現在のプロファイルはディレクトリの所有 UID が一致する場合に書き込める。
  参照プロファイルは自パッケージのみ読み取り可能。dalvik-cache は system 所有の通常ファイルで、
  公開またはアプリの共有 GID に読み取り許可があり、グループ・その他に書き込み許可がないものに限る。
- アプリ専用チャネルではパッケージのルート自体の削除や改名はできない。
  ディレクトリ改名後も単一名の openat は親ハンドルで解決する。複数成分や他の *at 操作は
  capcomp が保持するパスに依存する。

## 単体起動

次の例は新しい一時ファイルに F2FS を作成し、読み取り専用で接続する。
書き込み可能で起動する場合は `readonly=on` を外す。書き込み可能なディスクには
virtio-blk の FLUSH が必要。ディスクサイズは 4 KiB の倍数とする。

```sh
disk=$(mktemp)
truncate -s 384M "$disk"
mkfs.f2fs -f "$disk"
qemu-system-x86_64 -machine q35 -accel kvm -cpu host -smp 4 -m 1024 \
  -kernel build/f2fs_storage.elf -display none -serial mon:stdio -nic none \
  -drive "if=none,id=disk,format=raw,cache=none,readonly=on,file=$disk" \
  -device virtio-blk-pci,drive=disk,disable-legacy=on
unlink "$disk"
```

QEMU は Ctrl+A に続けて X で終了する。

## 実装と試験

- [virtio_blk.cc](virtio_blk.cc) は デバイスのキュー長と確保できた DMA 領域に応じて同時実行数を決める。
  要求ごとに 128 KiB の DMA バッファを持つ。メインスレッドが PCI INTx を受け、
  完了した要求の待機元を起こす。タイムアウト後の DMA 領域は再利用しない。
- [cpu_count.cc](cpu_count.cc) は L4Re Scheduler のオンライン CPU マップを数える。
  portable-f2fs の Reader と Writer はこの値をバッファプールの上限に使う。
  Writer は単一 CPU でも同期処理用に最低 2 枠を確保する。
- [check_storage.py](../tests/check_storage.py) は使い捨てのディスクで通常用 Task の
  マウントとエラー処理を確認し、[テスト専用 Task](test.cc) で並列書き込みと再起動を試す。
  同じディスクを Linux F2FS に渡して双方向に内容を照合し、fsync 直後の QEMU 強制停止から
  復旧した結果も Linux で検証する。
- 排他ロックを保持した子を SIGKILL で終了し、親が waitpid の直後に別の open から同じファイルをロックできることを確認する。
- VFS 試験では Linux 側が書いた内容をゲストが読み、4 スレッドで 128 KiB を超える
  ファイルを 4 本作る。別 Task、VM 再起動後、Linux カーネルの F2FS で全バイトを照合し、
  最後に読み取り専用ディスクで再起動する。シンボリックリンクとアプリ専用外部領域の
  内容も Linux から検査する。
- [fork と Binder の試験](../tests/android-linux.c) では、全体のマウント権限を持つ親と
  パッケージ用チャネルだけを持つ子の間で FD を往復させる。ファイル位置、書き込み制限、
  ロック解放、共有写像の継承とディスクへの反映を確認する。

試験には QEMU/KVM、Python 3、f2fs-tools、BusyBox、cpio、実行中の Linux に対応する
`/boot/vmlinuz-$(uname -r)` とカーネルモジュールが必要。
