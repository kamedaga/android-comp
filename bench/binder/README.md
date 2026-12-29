# Binder の往復遅延とスループット

同じ静的リンク済みの x86-64 ELF を KVM で動かし、別プロセス間の Binder 通信を測る。
Linux 側は Android SDK の kernel-ranchu と最小の initramfs で binderfs を使う。
L4Re 側は android-launcher が capcomp-runtime と linux-comp.so、android-comp.so、binder-comp.so を使って二つのタスクを起動する。
いずれもクライアントとサーバーは各1スレッドで、直接 BINDER_WRITE_READ を呼ぶ。Android framework、libbinder、サービス検索、VM 起動は測定区間に含めない。

## 実行手順

android-comp 直下から実行する。通常のビルド環境に加えて /dev/kvm、QEMU、cpio、taskset、Python 3、Linux Binder UAPI ヘッダーが必要。
Linux の既定カーネルは Android SDK の system-images/android-36/default/x86_64/kernel-ranchu。
別の場所にある場合は最初の run.py に --kernel を渡す。ホスト CPU 番号は環境に合わせて変更する。
同じタグで再実行するとその条件の CSV とログを上書きする。

```sh
make
bash bench/binder/build.sh
python3 bench/binder/run.py --cpus 6,7
```

通常構成は 1、2 vCPU について各5回ずつ起動し、Linux と L4Re の起動順を交互に入れ替える。
次の対照実験は標準の Fiasco ビルドを保持したまま、同じソースから単一 CPU 用の UP 版とスケジューラの周期を 500 µs にした MP 版を別ディレクトリに作る。
標準の MP 版は周期 1,000 µs。1 vCPU 指定だけでは UP 版には切り替わらない。

```sh
bash bench/binder/control.sh
python3 bench/binder/run.py --cpus 6,7 --vcpus 1 --guests gate,gate-up --tag gates
python3 bench/binder/run.py --cpus 6,7 --vcpus 2 --guests gate --tag gates2
python3 bench/binder/run.py --cpus 6,7 --vcpus 1 --guests l4-up --tag up-run
python3 bench/binder/run.py --cpus 6,7 --vcpus 1 --guests gate-tick500 --tag gate500
python3 bench/binder/run.py --cpus 6,7 --vcpus 1 --guests l4-tick500 --tag tick-run
python3 bench/binder/summary.py
```

## 結果の読み方

build/binder-bench/ のタグごとのディレクトリに results.csv、各起動のシリアルログ、実行環境とハッシュを記録した environment.txt を保存する。
summary.csv と gate-summary.csv は各起動の指標の中央値を示す。末尾2列は各起動で得た値の最小値と最大値。

- 同期（window=0）は要求と応答がそれぞれ bytes バイト。受信バッファの解放まで含めた1往復を1件とする。batch_p50_us は往復時間の中央値。
- oneway は1件ずつ送信し、16件ごと（64 KiB のみ4件ごと）にサーバーで受信と解放を終えてから逆方向の oneway で件数を返す。messages_per_s は確認応答の待ち時間込みの毎秒受信件数。確認応答自体は件数に含めない。batch_p50_us は一括分の時間。
- 各条件で32件のウォームアップと32件の速度確認を行い、速度に応じて本計測は128、2,048、32,768件。短い測定では p99 のサンプルが少なく、参考値にとどまる。ホストで校正した TSC を使用し、Binder ではゲストの CLOCK_MONOTONIC と総時間を照合する。
- gate 試験はネイティブ L4Re タスクで gate 作成、同じタスク内への capability 複製、複製だけの解放、元の gate の削除を個別計測する。16回の練習後に256回測る。

## データサイズと一時オブジェクト

[Binder のエンコード処理](../../binder/binder_ipc.cc#L425)では、今回のように FD と Binder オブジェクトを含まない本文を、最大で (63 − 3 − 2 × capability 数) × 8 バイトまで UTCB に格納できる。
[同期要求](../../binder/binder_ipc.cc#L1035)には資格情報、返信用 gate、経路の3個が付き、432 B まで。応答は0個で480 B まで、oneway は1個で464 B まで。
これを超えた方向ごとに一時 Dataspace が追加される。同期呼び出しでは毎回返信用 gate も作る。

Fiasco の src/kern/kobject.cpp で Reap_list::del() は削除対象があると current()->rcu_wait() を呼ぶ。
src/kern/context.cpp の MP 実装は RCU の猶予期間を待つ。UP 実装はその場で戻る。
周期の変更と UP 化はこの待ち時間の影響を調べる対照実験として使う。

## IPI を使う Fiasco の比較

l4re-lab/patches/rcu-ipi-26.09.0/build.sh で kernel をビルドしておく。
上記の標準構成の baseline と gate.elf を用意したうえで、同一の binder-bench とライブラリから試作版のイメージを作る。ホスト CPU は適宜変更する。

```sh
bash bench/binder/ipi.sh
python3 bench/binder/run.py --cpus 0-7 --vcpus 1,2,4,8 --guests gate,gate-ipi --runs 3 --tag rcu-gate
python3 bench/binder/run.py --cpus 0-7 --vcpus 1,2,4,8 --guests l4-ipi --runs 3 --tag rcu-binder
python3 bench/binder/run.py --cpus 0-7 --vcpus 4,8 --guests l4 --runs 3 --tag rcu-control
python3 bench/binder/ipi_summary.py
```

build/binder-bench/rcu-gate.csv と rcu-binder.csv を生成する。stock は標準版、ipi は試作版。
標準版の 1・2 vCPU の Binder 比較には先に測った baseline の5起動、ほかは各3起動を使う。

## 直接返信の比較

変更前の android-comp（76f18da、capcomp c91e161）で作った同じ RCU IPI カーネルの `l4-ipi.elf` を、再ビルド前に `build/binder-bench/l4-before.elf` として保存しておく。直接返信を導入した時点の `l4-ipi.elf` は `build/binder-bench/l4-direct.elf` に保存する。各イメージには同じ `binder-bench` を使う。

```sh
python3 bench/binder/run.py --cpus 0-7 --vcpus 1,8 --guests l4-before,l4-direct,linux --runs 3 --tag direct
```

直接返信は最上位の同期呼び出しで、返信本体と返信用 gate が UTCB に収まる場合に試みる。受信待ちに入る前の返信、ネスト中の呼び出し、FD・オブジェクト・外部 Dataspace を伴う返信は通常の受信スレッドが扱う。要求は引き続き受信スレッドを経由する。64 バイトの往復は小さい同期呼び出しの比較に使える。433 バイトからは要求に外部 Dataspace が必要になる。

## 転送領域の再利用

直接返信の比較に使った `l4-direct.elf` と、新たにビルドする `l4-ipi.elf` を比較する。古いイメージがない場合は `--guests l4-ipi,linux` で現行版と Linux だけを測れる。

```sh
make
bash bench/binder/ipi.sh
python3 bench/binder/run.py --cpus 0-7 --vcpus 1,8 --guests l4-direct,l4-ipi,linux --runs 3 --tag transfer
```

通常の同期要求は433バイト、oneway は465バイトから外部領域を使う。転送領域の再利用は、同じ強参照を保持したまま同じ送信先へ繰り返し送るときに効く。同期呼び出しでは要求を受信側の Binder バッファにコピーした後に、同じ領域へ返信を格納できる。oneway で渡す権限は読み取り専用。保持するのは Binder デバイスあたり送信・受信それぞれ1領域、各最大64 KiB。

オブジェクト・FD・TF_CLEAR_BUF を含む本文、64 KiB 超、転送領域が使用中の場合は従来の転送を使う。ベンチマークはウォームアップ後の定常状態であり、送信先の切替や初回割当のコストは別に評価する必要がある。

## 同期 RPC の区間計測

[現行版の区間計測](breakdown/README.md) で、要求の受付から引き渡し、直接返信、前の往復と重なる gate 解放を追跡できる。通常版、主要点だけを記録する版、Linux 内部まで記録する版、素の L4 IPC の4条件を比較する。

## 返信時の capability 解放

同期 RPC の返信後、サーバーが持つ返信用 gate と経路用 gate が 1 つずつなら、既存の `L4::Task::unmap_batch` で両方を外す。経路用 gate が複数ある場合や一括解放が失敗した場合は従来の個別解放を行う。RPC 間で gate を共有せず、呼び出しごとのラベルと死亡監視を維持する。

個別解放版の `l4-ipi.elf` を `build/binder-bench/l4-separate.elf` として保存しておくと、同じカーネルとゲストで変更前後を交互に測定できる。

```sh
make
bash bench/binder/ipi.sh
python3 bench/binder/run.py --cpus 0-7 --guests l4-separate,l4-ipi --vcpus 1,8 --runs 5 --tag release
```

## 複数プロセスの同期 RPC と P99

android-comp 直下で実行する。既存の RCU IPI 構成を使い、Linux と L4 のゲストを交互に起動する。
同一の静的 ELF を使い、各 VM に 8 vCPU と 1 GiB を割り当てる。

```sh
bash bench/binder/load/build.sh
python3 bench/binder/run.py --load --cpus 0-7 --vcpus 8 --guests linux,l4-ipi --runs 3 --tag multicore
python3 bench/binder/load/report.py build/binder-bench/load/multicore
```

- 各 VM で 8 クライアントを別プロセスとして起動し、1、2、4、8 プロセスが同じサービスへそれぞれ 1 件ずつ同期要求を連続発行する。サーバーで受信するスレッドは 1、2、4、8 本。受信数ごとに再起動し、プールは計測前に全スレッドを起動する。
- 要求と返信はそれぞれ 64 B。1 対 1 と 8 対 8 では、要求中の登録済みコールバックと 4 KiB の memfd を Binder のオフセット表に指定するかどうかを変える。データ本体の読み書きは行わず受信 FD は毎回閉じる。返信は転送なし。毎回新規に Binder ノードや memfd を作る時間は含まない。
- 各条件で 64 回ずつ予熱後、共有メモリで計測開始を通知する。通常は 0.5 秒、参照・FD 転送時は 1.5 秒後に新規送信を止め、最後の返信の処理完了までを総時間とする。送信直前から返信の検査とバッファ解放までの TSC 差分を全件記録する。
- 各起動の全クライアントの記録を合わせ、昇順の ceil(0.99 × 件数) 番目を P99 とする。起動ごとの値は results.csv、起動間の中央値は summary.csv と report.html に出力する。active_threads は返信を返したスレッドの異なる ID 数。min_count と max_count は参加クライアント別の完了件数の最小・最大。各回の start_skew_us で測定開始の最大のずれも確認できる。
- この試験は応答待ち中に次の要求を送らない。外部から一定の到着率を与える試験や Android アプリ全体の処理時間とは区別する。

L4 でクライアントの CPU 配置の影響だけを調べる場合は以下を使う。各クライアントのスケジューラが許可するゲスト CPU を順に 0 から 7 に固定し、サーバー側の設定は維持する。出力先は build/binder-bench/load/spread/multicore。

```sh
bash bench/binder/load/build.sh spread
python3 bench/binder/run.py --load --spread --cpus 0-7 --vcpus 8 --guests l4-ipi --runs 3 --tag multicore
```

両方の結果があれば、次のコマンドで 3 構成を同じ表にまとめる。

```sh
python3 bench/binder/load/report.py build/binder-bench/load/{multicore,spread/multicore}
```
