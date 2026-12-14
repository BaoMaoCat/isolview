from pathlib import Path
import csv,statistics as st,zipfile,html
R=list(csv.DictReader(open('summary.csv',encoding='utf-8-sig')))
D=list(csv.DictReader(open('raw.csv',encoding='utf-8-sig')))
F=[list(map(int,r)) for r in csv.reader(open('focus.log')) if r[0] in ('0','1')]
assert len(D)==1340 and len(F)==60
with open('focus.csv','w',newline='') as f:
 w=csv.writer(f);w.writerow(['view','batch','mode_0_fixed_1_rotate32_2_unique','p50_ns','p95_ns','p99_ns']);w.writerows(F)
names='''timer 空计时对照
system_stat 系统文件 stat
system_access 系统文件 access
system_read4K 系统文件开读关 4 KiB
system_read64K 系统文件开读关 64 KiB
system_attr 系统文件标签查询
system_dir 枚举 /system
sys_dir 枚举 CPU 目录
proc_stat /proc/version stat
proc_read /proc/version 读取
proc_live /proc/uptime 读取
deep_stat 深层 sysfs stat
deep_read 深层 sysfs 读取
sys_link 电池符号链接读取
data_statfs /data statfs
storage_stat /storage stat
data_stat 写层文件 stat
data_read4K 写层开读关 4 KiB
data_dir 写层小目录枚举
data_dir64 写层目录枚举 64 项
data_open 打开再关闭
data_random4K 随机 pread 4 KiB
data_seq1M 顺序 256 × 4 KiB
data_pread4K pread 4 KiB
data_pread1M pread 1 MiB
data_mmap4K mmap 4 KiB 触页
data_mmap1M mmap 1 MiB 逐页触读
miss_stat 缺失文件 stat
miss_open 缺失文件 open
data_pwrite4K pwrite 4 KiB
data_pwrite1M pwrite 1 MiB
data_sync4K 写 4 KiB + fsync
data_create4K 同名建写删 4 KiB
data_mkdir 同名建目录再删除
data_rename2 重命名往返两次
data_setx 写用户扩展属性
data_getx 读用户扩展属性
data_mix 查询、读、写、改名及删除
data_create1M 同名建写删 1 MiB
data_append 追加 4 KiB''';N=dict(l.split(' ',1) for l in names.splitlines())
def series(key,v):
 return [int(r['p50_ns'])/1000 for phase in ['r','s'] for r in D if r['phase']==phase and r['test']==key and r['view']==str(v)]
def fs(v,m):return [r[3]/1000 for r in sorted(F) if r[0]==v and r[2]==m]
def chart(title,groups,top,split=False):
 colors=['#d46131','#146c74','#7967b8','#64748b']
 o='<div class="card"><h3>'+title+'</h3><div>'+''.join(f'<span style="color:{c}">● {k}　</span>' for c,(k,l) in zip(colors,groups))+'</div><svg viewBox="0 0 580 270" width="100%" role="img" aria-label="'+title+'">'
 for i in range(5):
  y=225-i*49
  o+=f'<path d="M55 {y}H554" stroke="#e1e6ec"/><text x="46" y="{y+4}" text-anchor="end">{top*i/4:g}</text>'
 x=lambda i:55+495*i/(len(groups[0][1])-1)
 if split:o+=f'<path d="M{x(7.5)} 15V228" stroke="#9ca3af" stroke-dasharray="4 4"/><text x="120" y="18">常规预热</text><text x="305" y="18">增加 CPU 预热</text>'
 for c,(k,l) in zip(colors,groups):
  co=[(x(i),225-v/top*196) for i,v in enumerate(l)]
  o+='<polyline fill="none" stroke-width="2.5" stroke="'+c+'" points="'+' '.join(f'{u},{v}' for u,v in co)+'"/>'
  for i,(u,v) in enumerate(co):
   o+=f'<circle cx="{u}" cy="{v}" r="3.6" fill="{c}"><title>{k} · {i+1} · {l[i]:.3f} µs</title></circle>'
 for i in range(len(l)):o+=f'<text x="{x(i)}" y="247" text-anchor="middle">{i+1}</text>'
 return o+'</svg></div>'
def table(p):
 h='<div class="scroll"><table><thead><tr>'+''.join('<th>'+s+'</th>' for s in ['每轮操作','次数','宿主 p50','视图 p50','配对倍数','视图较慢','宿主 p95','视图 p95','宿主 p99','视图 p99'])+'</tr></thead><tbody>'
 for r in R:
  if r['phase']!=p:continue
  n=N[r['test']];q=float(r['median_paired_ratio']);cls='slow' if q>=1.5 else ('fast' if q<=0.9 else '')
  if r['status']!='OK' or r['test']=='timer':
   n+=' · '+{'SIZE':'返回量不同','ENOENT':'ENOENT','OK':'对照'}[r['status']];cls='dim'
  h+=f'<tr><td title="{r["test"]}">{n}</td><td>{r["samples_per_run"]}</td>'
  for key in ['p50','p95','p99']:
   for v in ['host','view']:h+=f'<td>{float(r[v+"_"+key+"_us"]):.3f}</td>'
   if key=='p50':h+=f'<td class="{cls}">{q:.3f}×</td><td>{r["view_slower_pairs"]}/{r["pairs"]}</td>'
  h+='</tr>'
 return h+'</tbody></table></div>'
h="""<!doctype html><html lang="zh-CN"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>isolview · 文件系统性能对照</title>
<style>body{margin:0;background:#f3f6f8;color:#162e41;font:15px/1.7 "Microsoft YaHei",sans-serif}main{max-width:1220px;padding:3vw;margin:auto}header{background:#123544;color:white;padding:32px;border-radius:16px}h1{font-size:clamp(24px,4vw,40px);margin:8px 0}h2{margin:30px 0 10px}h3{margin:0 0 8px}header small{color:#99dedb;letter-spacing:1px}.grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(min(100%,440px),1fr));gap:14px}.card,details,.scroll{background:white;border:1px solid #dae2e7;border-radius:12px;padding:16px;margin-top:12px}.scroll{overflow:auto;padding:0}svg text{font-size:12px;fill:#526779}table{border-collapse:collapse;width:100%;white-space:nowrap;font-size:13px;font-variant-numeric:tabular-nums}td,th{padding:8px 9px;text-align:right;border-bottom:1px solid #edf0f2}th{background:#e4eef1}td:first-child,th:first-child{text-align:left;position:sticky;left:0;background:#f6f9fa}tr:hover td{background:#eef8f8}.slow{color:#ac3e18;font-weight:bold;background:#fff3eb}.fast{color:#146c74;font-weight:bold}.dim{color:#778694}summary{cursor:pointer;font-weight:bold}p{max-width:100ch}b{color:#0b6d73}header b{color:#a5efdc}@media print{main{padding:0}.card,tr{break-inside:avoid}td,th{padding:3px;font-size:9px}header{color:#123544;background:white}}</style><main>
<header><small>ISOLVIEW　 /　 PIXEL 8 PRO　 /　 2026-12-13</small><h1>隔离视图与宿主文件系统性能</h1>Android 17　·　6.1.172　·　ARM64　·　CPU 4<br>18 组配对，另做文件名复用专项。主测试共 1,534,000 次计时操作，不含预热和计时对照。</header>
<h2>反复创建同名文件的成本逐轮上升</h2>
<p>在同一路径上创建、写入 4 KiB、关闭并删除文件，隔离视图的 p50 从第一轮 <b>125.7 µs</b> 升至第十八轮 <b>986.5 µs</b>。第九轮起加入 CPU 预热，两阶段绝对值需分开看。两阶段内部均逐轮上升。宿主没有相同趋势。</p>
<div class="grid">"""
h+=chart('同名建写删 · 各轮 p50（µs）',[('隔离视图',series('data_create4K',1)),('宿主',series('data_create4K',0))],1000,True)+chart('独立复测 · 各批 p50（µs）',[('隔离固定',fs(1,0)),('隔离每次新名',fs(1,2)),('隔离轮换 32 名',fs(1,1)),('宿主固定',fs(0,0))],140)
h+="""
</div><p>专项换用新建目录，每种策略每批 300 次，三种策略轮换顺序，连续 10 批。隔离视图固定名从 64.5 升至 126.9 µs，轮换 32 个名字从 60.2 到 64.6 µs，每次新名从 52.6 到 55.9 µs。随后同一目录换新名再测为 70.4 µs，切回原名为 129.2 µs。结果支持优先分析同名路径复用，未定位内核根因。</p>
<h2>打开文件与读取内容的成本不同</h2>
<div class="grid"><div class="card"><h3>打开再关闭约 2.70 倍</h3>对写层文件重复打开再关闭，宿主 2.36 µs，隔离视图 6.37 µs。打开、读取 4 KiB、关闭合计多约 4.54 µs。两项在 10 对测试中均为视图较慢。</div><div class="card"><h3>复用文件描述符后，读性能接近</h3>随机读 4 KiB 的 p50 均为 0.773 µs。单次读 1 MiB 的配对中位倍数为 1.012，单次写 1 MiB 为 1.062。测试为缓存读和缓冲写，不能推算闪存持续带宽。</div><div class="card"><h3>64 项目录枚举更快</h3>两边均返回 1,584 字节，视图 p50 为 12.09 µs，宿主为 27.59 µs。仅限新建目录、相同条目数、单次 getdents64，未核验每条目录记录。</div><div class="card"><h3>同步落盘波动大</h3>4 KiB 写入加 fsync 的逐对比值从 0.20 到 4.32。仅 3/10 组隔离更慢，无法据此判定持久化性能有稳定优势。1 MiB 建写删未显式同步。</div></div>
<h2>主表 · 增加 CPU 预热的 10 组</h2><p>单位为微秒。每列分别取逐轮分位数的中位数。配对倍数先算同轮视图 p50 ÷ 宿主 p50，再取中位数，故与表中两列直接相除可能略有不同。大于 1 表示视图较慢。35 个返回量相同的成功项目中，21 项在全部 10 组都较慢。没有按应用调用频率加权。</p>"""
h+=table('s')+'<details><summary>展开第一阶段 8 组结果（常规预热）</summary>'+table('r')+'</details>'
h+="""
<h2>如何解读这些数据</h2><div class="card">
<p><b>执行环境</b>　同一台手机、同一内核、同一静态原生程序和 UID 0，单线程固定 CPU 4。宿主使用 ADB 的原挂载命名空间，隔离组在已装配的视图内运行。交替采用宿主先、视图先的顺序。持续负载组在每轮起始增加 250 ms CPU 预热，未锁 CPU 频率。系统热状态采样均为 0，电池 21.2–21.3 °C。</p>
<p><b>采样</b>　CLOCK_MONOTONIC 计时，单项超过 500 次先预热 50 次，其余预热 5 次。使用排序后零起始下标 floor(N × p) 取分位数。p99 在小样本中接近最大值。未扣空计时开销。第一阶段结束后保留工作目录继续第二阶段，重复操作存在历史累积效应。表中的同名建写删倍率不能外推到所有文件创建。</p>
<p><b>可比性</b>　两组均在 /data/local/tmp 下使用同一逻辑工作目录，每次验证本方标记可见且另一方标记不可见。主测每轮回读校验 1 MiB。除故意查询不存在的路径均返回成功。/proc/version 分别读到 220 和 326 字节，第一阶段小目录返回量也不同，单独标记。成功且长度相同不代表所有内容相同。64 项目录每轮重建。混合操作包括查询、开读关、新建写入、改名及删除。</p>
<p><b>边界</b>　测试应用的私有目录直接绑定到 F2FS，因此未替换 dyn.dex，也未使用已有探针对固定文件做覆盖。这里测的是原生文件操作，未测普通 App 域、冷启动、清缓存、真实应用帧率、并发负载、已有快照文件首次写入及删除。宿主也运行相同的修改版内核。数据无法衡量相对于原厂内核的开销。</p>
<p><b>收尾</b>　两次测试的工作目录和二进制均已清理。前后 /proc/isolation/status 内容和配置哈希一致。未拆卸视图或更改用户策略。</p></div></main></html>"""
Path('report.html').write_text(h,encoding='utf8')
with zipfile.ZipFile('measurements.zip','w',zipfile.ZIP_DEFLATED) as z:
 for f in ['raw.csv','summary.csv','focus.csv','focus.log','runs.log','steady.log','report.html']:z.write(f)
print('OK',len(h),len(D),len(F),h.count('<tr>'))

