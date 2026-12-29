# binder-comp.so の構成

[デバイス処理](binder.cc) の `write_read` がゲストのコマンドを読み、[トランザクション処理](binder_ipc.cc) の `transact` と `reply_transaction` が送信経路を選ぶ。受信側ではどの経路も `deliver_request` を通り、ゲストに渡すイベントとスレッドの処理状態を更新する。

| 調べたい処理 | 主な実装 |
|---|---|
| Linux の ioctl、BC / BR コマンド、オブジェクト形式 | [binder_abi.h](binder_abi.h) |
| プロセス内のデバイス状態、スレッドごとの要求と返信待ち | [binder_device.h](binder_device.h) |
| L4 IPC のラベル、メッセージ形式、高速転送のメタデータ | [binder_protocol.h](binder_protocol.h) |
| 受信スレッド、資格情報、複数フレームの組み立て | [binder_receiver.cc](binder_receiver.cc) |
| Parcel の変換、FD の転送、HIDL のバッファ再配置 | [binder_parcel.cc](binder_parcel.cc) |
| ノードとハンドルの参照管理 | [binder_objects.cc](binder_objects.cc) |
| 通常転送用の共有メモリの再利用 | [binder_transfer.cc](binder_transfer.cc) |
| チャネルの確立、ワーカー選択、ノード・FD の登録 | [binder_channel.cc](binder_channel.cc) |
| 同期 RPC の直接配送と返信待ち | [binder_sync.cc](binder_sync.cc) |
| oneway リングの送受信、通常キューとの順序維持 | [binder_oneway.cc](binder_oneway.cc) |

## 経路をまたぐ処理

- **同期 RPC** では `Looper::calls` が送信済みの呼び出し、`Looper::stack` が処理中の受信要求を持つ。返信待ち中に同じスレッド宛てのコールバックが来たら、`write_read` に戻って先に配送する。
- **oneway** では同じノードへの先行要求がリングに残っていれば、通常キューへの追加前に取り込む。処理中の要求は `BC_FREE_BUFFER` で解放されてから次を配送する。
- **送信先の寿命** は高速経路でロックを外す前に `Target_pin` で確保する。ロックを取り直した後に参照を解放する。チャネル登録後は送信先を再確認する。
- **FD の再利用** はファイル記述の同一性とアクセス権で判定する。受信側は登録枠の世代も確認する。基本枠と共有枠を使い切った場合は通常経路で転送する。

## 通信先と優先度継承

[チャネルの割り当て](binder_channel.cc) では担当チャネル数が最も少ないワーカーのうち、呼び出し元と同じ CPU のワーカーを優先する。CPU 番号は各 Looper が送受信時に取得し、1 ms 以内の観測値を再利用する。クライアントの移動が判明したら同期呼び出し時に通信先を選び直す。受信側はワーカーの移動を検出するとプールの世代を更新し、返信で再選択を促す。CPU 番号は候補の選択だけに使うため、観測後に移動しても同じチャネルで配送できる。

[優先度継承](binder_priority.h) では、通常の同期 RPC と直接配送の両方で呼び出し元の優先度を内部メッセージに載せ、ゲストへ渡す前に取り除く。受信側はノードの最低優先度も考慮し、要求ごとに変更前の継承値を保存する。返信時に一段ずつ戻すので、コールバック中も外側の要求の優先度が残る。oneway は呼び出し元から継承しない。RT 指定はノードに `INHERIT_RT` がある場合に限り [Android の変換規則](../include/scheduling.h) で扱う。

## 動作確認

リポジトリ直下で `make check` を実行する。[Binder 試験](../tests/binder-linux.c) は別 Task 間での委譲、ネストした RPC、FD の再利用、oneway の順序、死亡通知を含む。性能計測の手順は [Binder ベンチマーク](../bench/binder/README.md) を参照。
