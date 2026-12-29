"""Self-contained offline view of the measured stages and overlapping releases."""
import csv
import json
from pathlib import Path

root = Path(__file__).resolve().parents[3]/"build/binder-bench/breakdown"
def rows(name):
    with (root/f"{name}.csv").open() as f:
        return list(csv.DictReader(f))

labels = dict(entry="呼び出し開始 → gate 作成直前", gate="返信用 gate 作成",encode_send="要求の組み立て・送信準備",
              request_ipc="要求 IPC → サーバー受信",accept="受信・検証 → 受付応答直前",
              handoff="受付応答開始 → サーバーに引き渡し",service="サーバーに引き渡し → 返信の組み立て直前",
              reply_encode="返信の組み立て",reply_prepare="返信の送信準備",reply_ipc="返信 IPC → クライアント受信",
              receive="受信 → 返信の検証・格納直前",decode="返信の格納 → 受領確認直前",
              resume="受領確認開始 → 呼び出し元に引き渡し",return_user="引き渡し → ゲスト復帰",
              free="ゲスト復帰 → バッファ解放完了")
data={k:rows(k) for k in ('latency','stages','details','overlap','scheduling')}
data['minimal']=rows('minimal') if (root/'minimal.csv').exists() else []
examples={}
for row,span in zip(rows("stages-samples"),rows("release"),strict=True):
    assert all(row[k]==span[k] for k in ('cpu','mode','run','bytes','sample'))
    if row["bytes"]!="64": continue
    key=row['cpu']+row['mode']
    examples.setdefault(key,[]).append([int(row['run']),int(row['sample']),
        *[round(float(row[k]),4) for k in labels],
        *[round(float(span[k]),4) for k in ('previous_start','previous_end','reset_start','reset_end')]])
payload=json.dumps(dict(**data,examples=examples,labels=labels),ensure_ascii=False,separators=(',',':'))
page=Path(__file__).with_name("report.html").read_text()
(root/"report.html").write_text(page.replace("/*RESULTS*/",payload))
