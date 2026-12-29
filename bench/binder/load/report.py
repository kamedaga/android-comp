"""Compare the default runs and optionally a second directory of pinned L4 runs."""
import csv
import sys
from shutil import copyfile
from collections import defaultdict
from pathlib import Path
from statistics import median

from results import modes, pools

folder = Path(sys.argv[1])
groups = defaultdict(list)
if len(sys.argv) > 3:
    sys.exit("Supply the default run directory and optionally the spread run directory")
for index, root in enumerate(sys.argv[1:]):
    with (Path(root) / "results.csv").open() as f:
        for row in csv.DictReader(f):
            if index and row["guest"] != "l4-ipi":
                sys.exit("Expected supplemental L4 runs only")
            guest = "l4-spread" if index else row["guest"]
            key = (int(row["vcpus"]), int(row["clients"]), int(row["threads"]), row["payload"], guest)
            groups[key].append(row)
runs = {int(row["run"]) for rows in groups.values() for row in rows}
if not runs or runs != set(range(1, max(runs) + 1)):
    sys.exit("Invalid run numbers")
cases = [(c, t, "plain") for c in pools for t in pools]
cases.extend((n, n, m) for n in (1, 8) for m in modes[1:])
guests = ("linux", "l4-ipi", "l4-spread") if len(sys.argv) > 2 else ("linux", "l4-ipi")
vcpus = sorted({key[0] for key in groups})
metrics = ["rpc_s", "mean_us", "p50_us", "p99_us", "max_us", "active_threads", "min_count", "max_count"]
for cpu in vcpus:
    for case in cases:
        for g in guests:
            key = (cpu, *case, g)
            if sorted(int(r["run"]) for r in groups[key]) != sorted(runs):
                sys.exit(f"Missing or duplicate measurement: {key}")

def values(key, field):
    return [float(r[field]) for r in groups[key]]

with (folder / "summary.csv").open("w", newline="") as f:
    w = csv.writer(f)
    w.writerow(["vcpus", "clients", "threads", "payload", "guest", "boots", "total_samples",
                *metrics, "rpc_s_min", "rpc_s_max", "p99_us_min", "p99_us_max"])
    for key, rows in sorted(groups.items()):
        w.writerow([*key, len(rows), int(sum(values(key, "count"))),
                    *(round(median(values(key, m)), 4) for m in metrics),
                    *(round(fn(values(key, m)), 4) for m in ("rpc_s", "p99_us") for fn in (min, max))])

html = ['''<!doctype html><html lang="ja"><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Binder 同期 RPC 測定結果</title>
<style>
body{font:15px/1.65 system-ui,sans-serif;background:#f5f7fa;color:#17263d;margin:3% auto;max-width:1030px;padding:0 16px}
h1{font-size:28px;line-height:1.3}h2{font-size:19px;margin:26px 0 8px}p{margin:8px 0 16px}
section{overflow:auto}table{width:100%;border-collapse:collapse;background:white;font-variant-numeric:tabular-nums;white-space:nowrap}
th,td{padding:8px 12px;text-align:right;border-bottom:1px solid #e6ebf2}th{background:#eaf0f7}th:first-child,td:first-child{text-align:left}
em{font-style:normal;color:#70419a;display:block;font-size:13px}td b{display:inline-block;min-width:68px}b,a{color:#006958}small{font-size:13px;color:#465770}
label{display:inline-block;padding:8px 14px;border-radius:6px;background:#e6ecf4;margin:3px;cursor:pointer}
input{position:absolute;opacity:0}input:checked+label{background:#193959;color:white}
input:focus-visible+label{outline:3px solid #3798e0}.view{display:none}
#rate:checked~.rate,#tail:checked~.tail,#mid:checked~.mid,#avg:checked~.avg{display:block}
tr:hover td{background:#f3f9ff}details{margin-top:20px}summary{cursor:pointer}
</style><h1>Binder 同期 RPC の並列性能</h1>''']
labels = dict(plain="本文のみ", object="Binder オブジェクト", fd="FD", both="オブジェクト＋FD")
html.append(f'<p>KVM · 要求・返信 各 64 B · 各条件 {len(runs)} 起動の中央値 · Linux / <b>L4 Binder（RCU IPI）</b></p>')
views = [("rate", "rpc_s", "スループット（件/秒）"), ("tail", "p99_us", "P99（µs）"),
         ("mid", "p50_us", "P50（µs）"), ("avg", "mean_us", "平均（µs）")]
for name, metric, title in views:
    check = "checked" if name == "rate" else ""
    html.append(f'<input type="radio" name="m" id="{name}" {check}><label for="{name}">{title}</label>')
for name, metric, title in views:
    fmt = ",.0f" if name == "rate" else ",.2f"
    def cell(case):
        pair = [values((cpu, *case, g), metric) for g in guests]
        a, b = (median(x) for x in pair[:2])
        extra = f"<em>固定 {median(pair[2]):{fmt}}</em>" if len(pair) > 2 else ""
        detail = " / ".join(g + " " + ", ".join(format(v, fmt) for v in x) for g, x in zip(guests, pair))
        return f'<td title="{detail}">{a:{fmt}} / <b>{b:{fmt}}</b>{extra}</td>'
    html.append(f'<div class="view {name}">')
    for cpu in vcpus:
        html.append(f'<h2>{cpu} vCPU ・本文のみ　{title}</h2><section><table><tr><th>クライアント数</th>')
        html.extend(f'<th>受信 {t} 本</th>' for t in pools)
        html.append('</tr>')
        for c in pools:
            html.append(f'<tr><td>{c}</td>')
            html.extend(cell((c, t, "plain")) for t in pools)
            html.append('</tr>')
        html.append('</table></section><h2>要求に含めるデータ別の比較</h2><section><table>'
                    '<tr><th>転送内容</th><th>1 クライアント・受信 1 本</th><th>8 クライアント・受信 8 本</th></tr>')
        for m in modes:
            html.append(f'<tr><td>{labels[m]}</td>{cell((1,1,m))}{cell((8,8,m))}</tr>')
        html.append('</table></section>')
    html.append('</div>')
if len(guests) == 3:
    html.append("<p><em>固定は L4 の追加試験。各クライアントを別々のゲスト CPU に固定し、サーバー側は標準のまま測定。</em></p>")
html.append('''<p><small>左が Linux、右の緑色が L4。数値にポインターを合わせると起動ごとの測定値が表示されます。</small></p>
<details open><summary>測定条件</summary><p>独立したクライアントが各 1 件ずつ同期 RPC を連続発行。
固定数の受信スレッドを用意し、プールサイズを変えるたびに仮想マシンを再起動。
各クライアントで 64 回の予熱後、本文のみは 0.5 秒、転送ありは 1.5 秒間測定。
送信開始から返信の検証とバッファ解放までを計測し、起動ごとに参加クライアントの標本をまとめて分位点を算出。
毎回、登録済みのコールバック参照または 4 KiB の memfd を要求に載せ、受信した FD は返信前に閉じます。
返信は常に本文のみです。待ち行列に新規要求が到着し続ける開ループ負荷とは異なります。</p></details>
<p><a href="summary.csv">集計 CSV</a>　<a href="results.csv">各回 CSV</a>　<a href="environment.txt">測定環境</a></p></html>''')
if len(guests) == 3:
    for name in ("results.csv", "environment.txt"):
        copyfile(Path(sys.argv[2]) / name, folder / ("spread-" + name))
    html[-1] = html[-1].replace("</p></html>", '　<a href="spread-results.csv">固定配置の各回 CSV</a>　'
                                '<a href="spread-environment.txt">固定配置の測定環境</a></p></html>')
(folder / "report.html").write_text("\n".join(html), encoding="utf-8")
