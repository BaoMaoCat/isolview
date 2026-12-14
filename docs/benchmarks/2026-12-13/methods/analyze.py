from pathlib import Path
import statistics as s,csv,zipfile,json
out=[];raw=[]
for phase,pairs in [('s',10),('r',8)]:
 ds=[[{r[0]:list(map(int,r[1:])) for r in csv.reader(open(f'{phase}{i}_{j}.csv'))} for i in range(1,pairs+1)] for j in range(2)]
 for k in ds[0][0]:
  a,b=[[d[k] for d in t] for t in ds]
  for v,rows in enumerate([a,b]):
   for idx,vals in enumerate(rows): raw.append([phase,idx+1,v,k]+vals)
  def med(t,j):return s.median(r[j] for r in t)
  ratios=[y[5]/x[5] for x,y in zip(a,b)]
  status='OK'
  if k.startswith('miss_') and all(r[1]==r[0] and r[2]==2 for r in a+b):status='ENOENT'
  elif any(r[1] for r in a+b):status='ERROR'
  elif set((r[3],r[4]) for r in a)!=set((r[3],r[4]) for r in b):status='SIZE'
  row=[phase,k,status,pairs,a[0][0],*[med(t,j)/1000 for j in [5,6,7,8] for t in [a,b]],s.median(ratios),sum(r>1 for r in ratios),min(ratios),max(ratios),min(r[3] for r in a),max(r[4] for r in a),min(r[3] for r in b),max(r[4] for r in b)]
  out.append(row)
  if phase=='s' or status not in ['OK','ENOENT']:print(k,status,' '.join(f'{r:.3f}' for r in row[5:7]+row[9:11]+row[13:17]),row[17:21])
print(len(raw),sum(r[4] for r in raw),sum(r[4] for r in raw if r[3]!='timer'))
for name,head,rows in [('raw','phase,pair,view,test,n,errors,errno,return_min,return_max,p50_ns,p95_ns,p99_ns,mean_ns',raw),('summary','phase,test,status,pairs,samples_per_run,host_p50_us,view_p50_us,host_p95_us,view_p95_us,host_p99_us,view_p99_us,host_mean_us,view_mean_us,median_paired_ratio,view_slower_pairs,min_ratio,max_ratio,host_min_return,host_max_return,view_min_return,view_max_return',out)]:
 with open(name+'.csv','w',newline='',encoding='utf-8-sig') as f:
  w=csv.writer(f);w.writerow(head.split(','));w.writerows(rows)

