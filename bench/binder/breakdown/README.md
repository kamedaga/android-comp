# 直接返信・転送領域再利用後の Binder 区間計測

通常ビルドと同じワークツリーの `binder/` と `capcomp/linux/` を使い、一時コピーにだけ計測点を挿入する。[初期版の計測](../profile/README.md)とは別の実験で、死亡監視と呼び出しごとの返信 gate 作成を全条件で維持する。

## 再現手順

[通常ベンチマーク](../README.md)のビルド環境、同じテスト用 ELF、RCU IPI カーネル、KVM が必要。android-comp 直下から実行し、ホストの CPU 番号は環境に合わせる。再実行時には異なる出力タグを指定すると、以前のログと混ざらない。

```sh
make
bash bench/binder/build.sh
p=bench/binder/breakdown
bash "$p/build.sh"
python3 bench/binder/profile/run.py --breakdown --cpus 0-7  --vcpus 1 --runs 5 --tag cpu1
python3 bench/binder/profile/run.py --breakdown --cpus 8-15 --vcpus 8 --runs 3 --tag cpu8
python3 "$p/analyze.py" cpu1 cpu8
python3 "$p/report.py"
```

出力は `build/binder-bench/breakdown/`。ブラウザーで `report.html` を開く。外部のファイルは不要。CPU、本文長、計測点の指定を切り替えられる。64 B では試行ごとの時間軸も表示する。1往復のイベント列は次のコマンドでも確認できる。

```sh
python3 bench/binder/profile/timeline.py build/binder-bench/breakdown/cpu1/detail-1.log
```

## 条件と読み方

- raw は別 Task 間の `l4_ipc_call` と `l4_ipc_reply_and_wait`。同じ長さのワード列を返し、資格情報や権限を転送しない。512回の準備後に65,536回測る。
- control は通常のモジュール、light は主要な Binder 区間の記録版、detail は Linux syscall の入口、通知、ロック、解放なども記録する版。各1クライアント・1サーバー、サイズごとに32回準備して128回計測する。CPU 数を増やしてもクライアント数は変えない。
- [echo.c](../profile/echo.c) でクライアントの開始、BC_TRANSACTION 完了、BC_FREE_BUFFER 完了の TSC を記録する。計測用モジュールは TSC とイベント番号をメモリに貯め、最後の計測対象外の17 B の呼び出しで出力する。TSC 周波数はホストで3回測った中央値。実行コマンド、各 ELF のハッシュは各タグの environment.txt を参照。
- 各起動の結果は boots.csv。latency.csv は起動ごとの平均・p50・p99 それぞれの起動間中央値。p99 は128件から求めるため少数の外れ値の影響を受ける。
- stages.csv は計測版の全往復を15の重複しない区間に分けた算術平均。平均の合計を往復の平均と比較できる。全件についてTSCの順序と区間和を丸める前に検査する。区間ごとの p50 を足した値とは異なる。記録によりスケジューリングが変わるため、通常版の値に合わせた補正は行わない。
- handoff はサーバーで要求の受付応答を送る直前から、待機するゲストスレッドが要求を取り出し始めるまで。resume はクライアントで返信の受領確認を送る直前からゲストに返信を渡し始めるまで。いずれも別スレッドの処理、IPC、待機、スケジューリングを含む。request_ipc と reply_ipc は IPC 開始から相手側の受信復帰までの経過時間で、権限転送だけの時間は分離できない。
- overlap.csv の Gate_reset はサーバー側の `release_reply_gates(retired)` の開始から終了まで。返信用と経路用の gate をまとめた時間で、以前の返信用だけの値とは計測範囲が異なる。解放中に別スレッドが実行され得る。前の往復が終わっても解放が続く場合があるため、サーバーの返信順で対応付ける。release.csv は今回の開始を0とした前回と今回の解放時刻。scheduling.csv の prior=1 は前回の解放が今回の handoff 中に完了した往復。時間順序から因果関係は断定できない。
- details.csv は詳細版の補助区間。entry_lock は要求 ioctl と解放 ioctl の入口でのロック取得の合計。server_lock は受信内容の退避とロック取得。send_to_wait は受付応答からの復帰後、引き渡し前に直接待機に入った場合の時間で、入らなかった場合は0。irq_service はその往復中に始まった削除 IRQ 処理の合計。これらも壁時計時間であり、stages.csv に足さない。
- 各 -samples.csv は個別の往復。timeline64.csv は各条件の初回起動の64 B の全イベント。C と S はそれぞれクライアントとサーバーの Binder、L と M は同じ順で linux-comp。記号と挿入位置の対応は light/code/sites.tsv と detail/code/sites.tsv に出力する。

## 計測点を4か所に絞った確認

通常の区間計測のビルド後、要求受付の応答開始、サーバーへの引き渡し開始、返信受領の確認開始、クライアントへの引き渡し開始だけを記録する。通常版と交互に起動し、2区間の合計が記録点の増減でどの程度変わるかを確認する。

```sh
bash bench/binder/breakdown/build.sh minimal
python3 bench/binder/profile/run.py --breakdown --minimal --runs 5 --cpus 0-7 --tag minimal
python3 bench/binder/breakdown/minimal.py
```

minimal.csv の control_p50 と minimal_p50 は起動間中央値。handoff、resume、combined、total は全往復の平均、share は combined / total。
