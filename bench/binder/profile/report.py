"""Render the measured tables and additive stages as a standalone report."""
import csv
import json
from pathlib import Path

root = Path(__file__).resolve().parents[3] / "build/binder-bench/profile"

def load(name):
    with (root / (name+".csv")).open() as f:
        return list(csv.DictReader(f))

latencies = load("latency")
stages = load("stages")
components = load("components")
html = """<!doctype html>
<html lang="ja"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Binder 同期往復の内訳</title>
<style>
*{box-sizing:border-box}body{font:15px/1.6 system-ui,sans-serif;color:#1b2e42;background:#f4f6f8;margin:0}
main{max-width:1000px;padding:28px 18px;margin:auto}article{background:white;border:1px solid #dde3eb;border-radius:14px;padding:22px;margin:20px 0}
h1,h2{margin:0 0 8px;line-height:1.4}h1{font-size:30px}h2{font-size:19px}
small,p{color:#4a6073}p{margin:8px 0 0}select{font:inherit;border:1px solid #aaa;border-radius:6px;background:white;padding:4px 9px;color:inherit}
table{border-collapse:collapse;width:100%;font-variant-numeric:tabular-nums;white-space:nowrap}
th,td{padding:6px 9px;text-align:right;border-bottom:1px solid #e7edf3}th{font-size:13px;color:#4a6073}
th:first-child,td:first-child{text-align:left}tr.chosen{background:#e3f3f4;color:#075858}
.scroll{overflow-x:auto}#bars{display:flex;height:26px;margin:16px 0;border-radius:6px;overflow:hidden}
.dot{display:inline-block;width:12px;height:12px;margin-right:8px;border-radius:3px}strong{color:#085b68}
</style><main>
<small>Fiasco.OC 26.09.0　/　RCU IPI 有効　/　KVM　/　1 vCPU</small>
<h1>Binder 同期往復の内訳</h1>
<label>要求・応答それぞれの本文サイズ　<select id="size"></select></label>
<article><h2>往復時間の中央値（µs）</h2>
<div class="scroll"><table><thead><tr><th>片道</th><th>素の L4 IPC</th><th>通常版</th><th>時刻記録あり</th></tr></thead><tbody id="summary"></tbody></table></div>
<p>独立した3起動の p50 の中央値。素の L4 IPC は別タスク間の echo。通常版は Binder の返信バッファ解放までを含む。「—」は未測定。</p></article>
<article><h2>時刻記録ありの平均　<strong id="total"></strong></h2>
<div id="bars"></div><div class="scroll"><table><thead><tr><th>測定区間</th><th>平均 µs</th><th>割合</th></tr></thead><tbody id="parts"></tbody></table></div>
<p id="cleanup"></p><p>両タスクのイベントを時刻順に並べた経過時間。スケジューリング、別スレッドの処理、記録負荷も含む。区間ごとの CPU 使用時間は測定していない。</p></article>
<article><h2>返信用 gate の対照実験（µs）</h2>
<div class="scroll"><table><thead><tr><th>片道</th><th>通常版</th><th>死亡監視を外す</th><th>単一相手に固定</th></tr></thead><tbody id="variant"></tbody></table></div>
<p>各5起動。比較用の2構成は相手の異常終了を検出できない。固定版では古い返信の分離も保証されない。</p></article></main>
<script>
const [lat,st,comp] = VALUES;
const el=id=>document.getElementById(id);
const freq=n=>Number(n).toFixed(2);
const row=(n,cols)=>'<tr class="'+(n===el('size').value?'chosen':'')+'"><td>'+n+(Number.isFinite(Number(n))?' B':'')+'</td>'+cols.map(x=>'<td>'+x+'</td>').join('')+'</tr>';
const groups=[
 ['要求の受付・gate 作成・エンコード','#256c99',['request_entry','reply_gate_create','request_encode']],
 ['要求 IPC と受付応答の移動','#91b4d5',['request_transport','request_ack']],
 ['サーバーの受信からデコード直前まで','#c15226',['server_before_decode']],
 ['要求のデコードなど','#e19d38',['request_decode']],
 ['要求の受付応答からサーバーへの引き渡し','#137a72',['server_handoff']],
 ['サーバー側の ioctl と返信の準備','#46448f',['server_ioctl','reply_encode']],
 ['返信 IPC と受付応答の移動','#8f8acc',['reply_transport','reply_ack']],
 ['クライアント側の受信・デコードなど','#8d4d79',['client_before_decode','reply_decode']],
 ['返信の受付応答からクライアントへの引き渡し','#0c524f',['client_handoff']],
 ['アプリへの復帰とバッファ解放','#606c7e',['return_to_guest','free_buffer']]];
function render(){
 const s=st.find(r=>r.bytes===el('size').value), c=comp.find(r=>r.bytes===s.bytes);
 for(const [id,test,modes] of [['summary','measurement',['raw','control','probed']],['variant','variants-test',['control','noirq','fixed']]]){
 el(id).innerHTML=st.map(({bytes:n})=>row(n,modes.map(m=>{
 const v=lat.find(r=>r.test===test && r.mode===m && r.bytes===n);return v?freq(v.p50_us):'—'}))).join('')}
 el('total').textContent=freq(s.total)+' µs　/　'+s.count+' 往復';
 el('parts').innerHTML='';el('bars').innerHTML='';
 for (const [label,color,keys] of groups){
 const t=keys.reduce((v,k)=>v+Number(s[k]),0),pct=100*t/s.total;
 el('bars').innerHTML+='<div title="'+label+'" style="background:'+color+';width:'+pct+'%"></div>';
 el('parts').innerHTML+=row('<span class="dot" style="background:'+color+'"></span>'+label,[freq(t),pct.toFixed(1)+'%'])}
 el('cleanup').textContent='要求の受信後、デコードに入る前に前回の返信の後処理（stack.pop_back）が完了した割合は '+(c.previous_cleanup_at_server*100).toFixed(1)+'%。';
}
el('size').innerHTML=st.map(s=>'<option value="'+s.bytes+'">'+s.bytes+' B</option>').join('');
el('size').value='64';el('size').onchange=render;render();
</script></html>"""
(root/"report.html").write_text(html.replace("VALUES",json.dumps([latencies,stages,components])))
