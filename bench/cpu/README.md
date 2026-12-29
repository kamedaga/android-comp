# Android 起動時の CPU とスレッドの計測

通常の Android イメージをビルドした作業環境で、android-comp の直下から実行する。
L4RE_LAB_DIR、既存の RCU IPI 版カーネル、Android SDK の API 36 default x86_64、KVM、X11、ホスト CPU 16–23 を使う。Python は 3.10 以上を想定する。
計測用に capcomp のソースを build/cpu-profile/source に複製する。SDK のインストール名にも cpu を付け、通常版を維持する。
CPU の割り当てとタイムスライスは変更しない。

```bash
set -e
bash bench/cpu/build.sh
for i in 1 2 3; do
    bash bench/cpu/boot.sh "sample$i" trace
    bash bench/cpu/boot.sh "control$i" control
    bash bench/cpu/linux.sh "linux$i"
done
python3 bench/cpu/analyze.py sample{1..3} control{1..3} linux{1..3}
```

測定名は実行ごとに新しくする。計測版は sample、通常版は control、Android Emulator は linux で始める。Linux は測定専用の AVD を作成し、既存 AVD のデータを使わない。
計測用 VM は同時に一つだけ起動し、終了時に閉じる。計測版はモニター開始から 40 秒で記録を凍結し、シリアル出力が完了するまで待つ。ホーム表示が記録範囲外の場合やログが欠落した場合、解析はエラーにする。

## moe の追加診断

Fiasco の JDB が有効な構成で、各起動を一度だけ止める。シリアルからカーネルオブジェクト一覧を取得し、moe の CPU 番号と累積時間を読む。
起動時間の比較には含めない。各時点は別々の VM から得た値で、時点間の差には起動ごとの変動が入る。

```bash
for stage in 3s 8s server ready home; do
    bash bench/cpu/boot.sh "moe-$stage-1" "moe-$stage"
done
```

解析を再実行すると moe-区間名-測定番号.log も集計に含まれる。
時刻は停止要求の契機になったログ行のホスト受信時刻。JDB の時刻表示には丸めがある。

## 出力と読み方

build/cpu-profile/index.html をブラウザで開く。追加のサーバーは不要。時刻の原点は QEMU または Emulator の起動要求、終点は Launcher3 の初回 Displayed ログの受信時刻。

| ファイル | 内容 |
|---|---|
| boots.csv | 各回のホーム表示時刻、vCPU 合計実行時間と実行待ち、測定品質 |
| cpu.csv | 500 ms ごとのホスト実行時間、実行待ち、ゲスト観測時間、ゲスト非アイドル時間。単位は秒 |
| threads.csv | 登録単位のプロセス、最終スレッド名、登録 CPU、合計と各区間の実行時間。時間列は ms、開始と終了は秒 |
| intervals.csv | 全回共通の時間帯別の CPU 負荷と登録 CPU 別のスレッド実行時間。時間帯は目安で、イベントの実時刻は HTML に表示 |
| moe.csv | 追加診断を実施した場合の JDB の読み取り値 |

- ゲストの CPU 負荷は Fiasco の idle_time 差分から算出する。最初のサンプルより前は対象外。カウンタの粒度や時計の差により微小な負値も出る。CSV は生の差分を保持する。
- stats_time は 250 ms を目安に取得し、実測した間隔の重なりで按分する。時刻は TSC と同期ログの受信時刻の差の中央値で合わせる。統計には登録前に当該 L4 スレッドが消費した初期化時間を含み得る。
- スレッドは計測回と serial で識別する。PID と TID はタスク間で重複し得る。補助スレッドは PID と TID が 0。state の e は終了、active は表示時点で登録中、lost は最後の取得以降が欠測。登録 CPU はイベント時の APIC ID で、移動履歴を表さない。
- capcomp の実行スレッドと create_native_thread 経由の補助スレッドを追跡する。独立したドライバや L4Re の全タスクを個別にカバーしてはいない。moe は別計測のため同じグラフの値と直接加算しない。
- ホストの schedstat は約 100 ms 間隔で vCPU スレッドを採取する。VM exit などを含む。ホストの実行待ちとゲスト内の待ち時間は別の指標。Linux 版では QMP で vCPU とホスト TID を対応付ける。
