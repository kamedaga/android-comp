# android-comp

[capcomp](https://github.com/kamedaga/capcomp) 上で無編集の Android 16 (x86-64) を動作させるための互換モジュールおよびドライバ群である。
L4Re 上で Linux カーネルに依存せず、Android 固有の実行環境・Binder・プロセス起動・ネットワークを構成する。

## 構成

| コンポーネント | 役割 |
|---|---|
| `android-comp.so` | 制御ソケット、ログ、プロパティ、VFS / マウント、Zygote 通信、ネットワーク関連 syscall の拡張モジュール |
| `binder-comp.so` | `/dev/binder`・`/dev/hwbinder`、トランザクションおよび FD 転送の拡張モジュール |
| `android-launcher` | 起動設定の実行、資格情報の発行、子 Task の生成・回収、Capability の配布 |
| `android-network` | lwIP と uBPF を用いた独立 Task ベースのネットワークサービス |
| `capcomp` (submodule) | 静的ローダー `capcomp-runtime` および Linux 互換層 `linux-comp.so` |

Task ごとに `linux-comp.so`・`android-comp.so`・`binder-comp.so` の組み合わせを起動設定で選択できる。

## ビルドと実行

```sh
git clone --recurse-submodules https://github.com/kamedaga/android-comp.git
cd android-comp
make -C capcomp l4re-build
make
make check
```

| コマンド | 内容 |
|---|---|
| `make` | `android-launcher`、`capcomp-runtime`、`linux-comp.so`、`android-comp.so`、`binder-comp.so` を `build/` に生成 |
| `make launcher` | `android-launcher` 単体をビルド |
| `make check` | Binder・Android・Launcher の試験を実行（Android SDK 不要） |
| `make network` | `android-network` をビルド（Android 16 x86-64 SDK イメージが必要） |
| `make check-network` | `netd` および `android_network` のネットワーク試験を実行 |

- ホストの依存パッケージは [capcomp のビルド手順](https://github.com/kamedaga/capcomp#ビルドと実行) を参照。試験には `linux/android/binder.h` と `musl-gcc` が必要（`make -C capcomp musl` で導入可）。
- 構築済みの L4Re 環境は `L4RE_LAB_DIR`、別の `capcomp` 作業ツリーは `CAPCOMP_DIR`、QEMU のソフトウェア実行は `L4RE_ACCEL=tcg` で指定する。
- `make network` / `make check-network` は Android SDK の `system-images;android-36;default;x86_64`（rev.2）を使用する（`ANDROID_SYSTEM_IMAGE` または展開済みディレクトリの `ANDROID_NETWORK_DIR` で指定可、`debugfs`・`xxd` が必要）。

## ライセンス

[MIT ライセンス](LICENSE)。外部コンポーネントの表記は [THIRD_PARTY_NOTICES](THIRD_PARTY_NOTICES) を参照。Android の試験用イメージおよび抽出したバイナリは本リポジトリに含めない。
