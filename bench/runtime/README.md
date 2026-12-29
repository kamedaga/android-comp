# Android Runtime の比較

Android 16 x86_64 の `app_process64` で同じ DEX と JNI ライブラリを実行し、ホーム表示後の処理時間を比べる。ホーム表示までの時間は測定対象に含めない。

## 実行手順

通常の Android 起動に使うビルド一式、`tools/prepare-art.py` で作った ART イメージ、JDK、Android SDK の Build Tools 36.0.0、NDK r29、Emulator と Android 36 default x86_64 イメージを用意する。KVM とウィンドウ表示が利用できる環境で、既存の QEMU を終了してから android-comp 直下で実行する。

```sh
export ANDROID_HOME="$PWD/../Android/Sdk"
bash bench/runtime/build.sh
python3 bench/runtime/run.py --cpus 16-23 --runs 3
```

`--cpus` はホストに合わせて変更できる。省略時は CPU の制限を追加しない。ゲストは両方とも 6 vCPU、10 GiB。NDK の場所は `ANDROID_NDK_HOME`、Fiasco のディレクトリは `FIASCO_DIR` で変更できる。カーネルを変更する場合は build.sh を再実行する。

通常起動用のファイルは変更しない。L4Re では起動設定と Framework アーカイブのコピーを使い、UID 2000 で計測用プロセスを追加する。Java の main に入ってから44秒待つ。Linux では毎回一時 AVD を作り、ホーム表示後に adb shell から実行する。L4Re でホーム表示よりも先にテストが開始した場合、集計は失敗する。両環境でプロセスの起動時点、常駐サービス、GC、描画方式が異なる。

## 出力と読み方

`build/runtime-bench/` に実行ログ、`summary.csv` と `layout.csv` を出力する。同じ番号で再実行すると結果を上書きする。集計だけを再実行するには `python3 bench/runtime/summary.py build/runtime-bench 3` を使う。

- `summary.csv` は各回の経過時間と中央値を ms で示す。ratio は L4Re / Linux。speedup は各環境の1スレッドの中央値を同じ仕事量の並列実行の中央値で割った値。ワーカーの生成と join は除き、開始・完了の同期は含む。
- `native` と `java` は同じ xorshift32 の計算結果を照合する。`java_first` はウォームアップ前の別の試行。`java_alloc` は128バイトの配列40万個を確保し、最後の4,096個を保持する。GC による中断も含む。
- `class_first` と `class_again` は preloaded-classes の android. で始まる先頭4,096件を初期化せずに解決する。Zygote の事前読込とは作業内容が異なる。
- `gettid` と `clock_raw` は syscall を明示的に呼ぶ。`clock` は Bionic の clock_gettime。`open_close` は /system/etc/preloaded-classes に対する openat と close の組。
- `map_unmap` は未使用の4 KiB、`protect_pair` は書込み済みの4 KiB への RW → R → RW。`map_touch_free` は64 MiB の匿名写像から解放まで。初回書込みと再書込みは各ページの先頭1バイトが対象。
- `layout.csv` は同じ1ページの権限変更往復を1組あたり µs で示す。別の連続した2,049ページのうち奇数番だけを読み取り専用にし、保護属性の境界を0、512、2,048、0個と変える。各条件で300往復を3回測り中央値を採る。分割や復元の時間は含めない。
- 時間は同一ホスト上で KVM の TSC が同じ周波数で進むことを前提とする。Linux ゲストで System.nanoTime と TSC から求めた周波数の中央値を両環境に適用する。guest monotonic / TSC はゲスト時計の進み方の確認用。
