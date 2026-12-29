# 同期 Binder の区間測定

対象は android-comp 76f18da、capcomp c91e161、Fiasco.OC 26.09.0（AMD64、MP、CONFIG_RCU_IPI=y）。KVM の 1 vCPU で、ゲストの両タスクの TSC を同じ時間軸で扱う。

区間計測用の4種類の binder-comp.so はすべて git archive で 76f18da のソースを取り出して作る。直接返信の導入前の計測点を維持するため、このコミットを含む履歴が必要。linux-comp.so とランタイムは build/ にあるものを使う。

## 実行

android-comp 直下で実行する。[通常ベンチマーク](../README.md)の build.sh と、l4re-lab/patches/rcu-ipi-26.09.0 の build.sh kernel を実行済みとする。ホスト CPU 番号は環境に合わせる。

```sh
p=bench/binder/profile
bash "$p/build.sh"
python3 "$p/run.py" --cpus 6,7 --runs 3
python3 "$p/run.py" --cpus 6,7 --runs 5 --variants
python3 "$p/analyze.py"
python3 "$p/report.py"
```

出力先は build/binder-bench/profile/。report.html は単独でブラウザーで開ける。ログと起動条件は measurement/ と variants-test/ に保存する。同名のファイルは再実行で置き換わる。起動回数を減らす場合は別の出力先で実施し、古いログが集計に残らないようにする。

- raw は別々の L4Re タスクで1本の IPC gate を使い、l4_ipc_call と l4_ipc_reply_and_wait で同じワード数を返す。512回ウォームアップ後に65,536回測る。Binder の受付応答、資格情報や capability の転送は含まれない。
- control は通常の binder-comp.so。echo.c が元の C ベンチマークのサーバーを使い、各サイズで32回のウォームアップ後に128回を測る。クライアントの送信開始から BR_REPLY の受領と BC_FREE_BUFFER の終了まで。要求と応答の本文は同じサイズ。
- probed はコピーした Binder に probes.patch を適用したもの。タスクごとのメモリに記録し、全測定の終了後に17 B の echo を合図に出力する。シリアル出力は計測外。時刻記録は割り込みやスレッドの切り替わる位置も変え得るため、一定量のオーバーヘッドを引く補正は行わない。
- noirq は echo の返信用 gate の dec_refcnt(1) を省き、呼び出し側が元の参照を残す。相手が返信用参照を捨てても自動削除されず、最終削除のタイミングも変わる。
- fixed は noirq に加え、単一の相手と直列に echo する間だけ同じ返信用 gate とラベルを使い続ける。

**noirq と fixed は計測専用。** 相手が返信前に終了した場合の検出を維持できず、fixed では遅れた返信も分離できない。通常の Android には組み込まない。専用のテスト用 .so とイメージは profile/ のビルド領域にだけ作成する。

## 集計

- boots.csv は起動ごとの統計。latency.csv は各列の起動間中央値。count はそれぞれ往復数と起動数。128件からの p99 は外れ値に影響される。
- stages.csv は記録版の平均経過時間（µs）。全サンプルで起点から終点までを17区間に分け、合計が往復時間と一致するか検査する。components.csv は内訳の補助計測であり、stages.csv に足すと二重計上になる。各ファイルの -samples.csv 版には個別の往復を記録する。
- request_transport と reply_transport は送信側の IPC 呼び出し直前から受信側の ipc_wait 復帰まで。request_ack と reply_ack は受付応答の送信直前から相手の ipc_call 復帰まで。スケジューリングも含む。
- server_before_decode は要求受信から receive_frame 直前まで。ロック取得や前回の後処理が重なる。previous_cleanup_at_server は、その間にサーバーの stack.pop_back() が終了した往復の割合。deletion_irqs はクライアントで処理した削除 IRQ 件数の1往復あたり平均。
- server_handoff と client_handoff は受付応答を受けてから相手の deliver が要求または返信の引き渡しを開始するまで。後処理、待機、通知、スケジューリングなどを含み、pthread_cond_wait の単体コストではない。
- alloc_attach は送信側の Dataspace 確保・マッピング・ゼロ初期化など、info_attach は受信側の情報取得とマッピングなど、copy_detach は受信バッファへのコピー・一時マッピングの解放とオフセット検査を含む。送信側の破棄処理は別区間にも現れる。

個別の時系列は次のコマンドで確認できる。C がクライアント、S がサーバー。後続の1文字の記録位置は probes.patch に対応する。

```sh
python3 bench/binder/profile/timeline.py build/binder-bench/profile/measurement/probed-1.log
```
