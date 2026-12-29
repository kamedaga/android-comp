# Scheduler Proxy の評価

[第6章の測定結果](RESULTS.md) に Linux と変更前後の L4Re の比較、待ち時間の偏り、計測上の制約をまとめた。

KVM で VM を一つずつ起動する。既定値はホスト CPU 16–23、ゲスト 6 vCPU。Android 起動は 10 GiB のウィンドウ付き VM、短い単体試験は 1 GiB のシリアル VM で実行する。android-comp 直下から実行し、通常版と同じ L4Re 環境および RCU IPI 版 Fiasco を使う。

| 名前 | 実行条件 |
|---|---|
| linux | Android SDK の kernel-ranchu。ホーム表示は Android Emulator |
| fixed | 比較用に保存した変更前の構成。Android はサービスごとの固定マスク、単体試験は既存の TID 分散 |
| place | `--place` による初期配置のみ |
| balance | 通常起動と同じ初期配置と動的移動 |

## 計算、生成、Binder

```bash
bash tools/build.sh
bash bench/scheduler/build.sh
python3 bench/scheduler/run.py run1 --runs 3 --guests linux,place,balance
python3 bench/scheduler/report.py --work build/scheduling/run1 --binder build/scheduling/run1
```

測定名は毎回新しくする。`--tests work` で計算と生成のみ、`--tests 8,1,2,4` で Binder のスレッドプール別の試験のみ実行できる。変更前のビルド一式がある場合は `--guests linux,fixed,place,balance` で比較する。各回で Linux の initramfs と L4Re の ROM に同じ静的リンク済み ELF を入れている。時間はホストで校正した TSC から求める。

- parallel1 と parallel6 は同じ総計算量を 1 本と 6 本で処理する。ワーカー準備後に計時を開始する。
- skew2 は 18 本を起動し、準備時の APIC ID が同じ 2 本だけに仕事を与える。起動直後のワーカーを強制的に固定する操作は行わない。first_move_ms は開始後にどちらかの APIC ID の変化を観測した時刻。0 は観測なし。移動の指示時刻や連続的な移動履歴は取得していない。
- clone100 は pthread_create と join を 100 回、fork20 は fork、子の終了と waitpid を 20 回行う。各列は合計時間。L4Re の fork には既存のコンソールへの診断出力が含まれる。
- Binder は [既存の同時 RPC 試験](../binder/load/main.c) を使用する。各ゲストの全試行で同じコードを使い、RPC 時間を 64 ビットで保存する。プールごとの 1・2・4・8 クライアントと、1 対 1 および 8 対 8 のオブジェクト・FD 転送を含む。複数回実行時の P99 は各回の P99 の中央値。

## 優先度と vCPU 数の比較

```bash
python3 bench/scheduler/run.py share1 --runs 3 --guests linux,balance --vcpus 1 --tests share
for n in 1 2 4 6 8; do
    python3 bench/scheduler/run.py "scale$n" --runs 3 --guests linux,balance --vcpus "$n" --tests 4
done
python3 bench/scheduler/report.py --share build/scheduling/share1 --binder build/scheduling/scale{1,2,4,6,8}
```

- [share.c](share.c) は 1 vCPU 上の 2 本の計算スレッドで、nice 0 に対して nice 0、+2、+5、+10、+19 の仕事量の割合を測る。双方で同じ ELF を使い、L4Re には `android-comp.so` も読み込む。両スレッドは共通の TSC 区間で同じ整数演算を実行する。片方が全く進まなくても試験は終了する。割合は処理量からの推定で、スケジューラの会計値とは異なる。
- `--tests 4` はワーカー数を 4 に固定する。vCPU 数を変えても、同じクライアント数の列どうしを比較できる。プールだけを変える比較では vCPU 数を固定する。
- `--runtime DIR` で保存済みの capcomp-runtime、各 .so と scheduler-proxy を選択できる。ベンチマーク用 ELF と Launcher は共通のものを使う。比較対象ごとに別の出力先を指定する。
- `binder.csv` の `worst_max_us` は全試行の最大 RPC 時間、`worst_min_max_ratio` は試行ごとの最少処理件数を最多処理件数で割った値の最小値。1 に近いほどクライアント間で処理件数が揃っている。スループットと P99 だけでは見落とす極端な待ちを調べる。
- Linux で起動した CPU 数と L4Re のオンライン CPU 数を確認する。ホストで校正した TSC とゲストの時刻のずれが 3% を超える場合は元ログを残して VM を起動し直す。クライアントが計測終了までに開始できなかった試行はエラーとして停止する。

## Android の起動

```bash
for i in 1 2 3; do
    bash bench/cpu/boot.sh "place$i" place
    bash bench/cpu/boot.sh "balance$i" balance
    bash bench/cpu/linux.sh "linux$i"
done
python3 bench/scheduler/report.py --names place{1..3} balance{1..3} linux{1..3}
```

測定は VM 起動要求から Launcher3 の Displayed まで。通常の起動引数に `--stats` を追加し、移動回数と Proxy の実行時間も記録する。集計に使うカウンタはホーム表示より前の最後の統計行の値で、時刻は stats_s に残す。各時刻はホストがログを受信した時刻。Linux の初期ログはまとめて届くことがあるため、途中の時刻は logcat の時刻差も確認する。試行名が異なる場合は `--names balance1=experiment1` のように対応付ける。

変更前の構成での起動には `bash bench/cpu/boot.sh fixed1 fixed` を使う。`build/scheduling/fixed/` に変更前の build/{capcomp-runtime,linux-comp.so,android-comp.so,binder-comp.so}、boot/{modules.list,modules.pl,android.cfg,system.lua,system-files.lua}、launcher/android-network.lua をファイル名のまま保存しておく。共通の Android イメージとカーネルは全条件で同じものを使う。

集計は既定で `build/scheduling/report/` に保存する。work.csv と binder.csv には構成別の中央値、boot.csv と host.csv には試行単位の起動時刻と 0.5 秒ごとのホスト vCPU 実行率が入る。Android 起動後の Java と JNI は [Runtime 試験](../runtime/README.md) を使う。
