#!/usr/bin/env python3
from pathlib import Path
import hashlib,json,re,subprocess
E=Path(__file__).resolve().parent
b=json.loads((E/'before.json').read_text())
def sha(p):
 h=hashlib.sha256()
 with p.open('rb') as f:
  for block in iter(lambda:f.read(1024*1024),b''):h.update(block)
 return h.hexdigest()
allowed={
 'host':{'docs/U230_STATUS.md','docs/superpowers/specs/2026-11-17-u230-iqtaxi-integration-design.md','docs/superpowers/plans/2026-11-17-u230-iqtaxi-integration.md'},
 'fpga_driver':{'docs/U230_STATUS.md','docs/superpowers/plans/2026-11-07-u230-sdr-roadmap.md'}}
errors=[];changed={};checked=0
for name,repo in b['repos'].items():
 root=Path(repo['path']);changed[name]=[]
 if subprocess.check_output(['git','rev-parse','HEAD'],cwd=root,text=True).strip()!=repo['head']:errors.append(name+': HEAD changed')
 if hashlib.sha256(subprocess.check_output(['git','diff','--cached','--binary'],cwd=root)).hexdigest()!=repo['index_sha256']:errors.append(name+': index changed')
 for rel,digest in repo['files'].items():
  f=root/rel
  if not f.is_file() or sha(f)!=digest:
   changed[name].append(rel)
   if rel not in allowed[name]:errors.append(name+': unexpected change '+rel)
  checked+=1
for f,digest in b['protected'].items():
 if not Path(f).is_file() or sha(Path(f))!=digest:errors.append('Protected changed: '+f)
H=Path(b['repos']['host']['path']);spec=H/'docs/superpowers/specs/2026-11-17-u230-stream-stop-burst-sync-design.md'
docs=[spec,E/'README.md',E/'review.md']
for name,rels in allowed.items():docs.extend(Path(b['repos'][name]['path'])/rel for rel in rels)
runs=[]
for phase in range(4):
 path=E/f'timed-rx-phase-{phase}.log';txt=path.read_text();ok='PASS_U230_TIMED_RX ' in txt and 'FATAL:' not in txt
 runs.append({'test':'u230_timed_rx_tb','reset_phase':phase,'passed':ok,'log':path.name,'log_sha256':sha(path),'warning_count':txt.count('warning:')})
for test,marker in [('u230_timed_rx_mailbox_tb','PASS_U230_TIMED_RX_MAILBOX'),('u230_time_control_tb','PASS_U230_TIME_CONTROL'),('u230_time_control_rx_only_tb','PASS_U230_TIME_CONTROL'),('u230_iq_dma_lifecycle_tb','PASS_U230_IQ_DMA_LIFECYCLE'),('u230_iq_dma_drain_tb','PASS_U230_IQ_DMA_DRAIN')]:
 path=E/f'{test}.log';txt=path.read_text();runs.append({'test':test,'passed':marker in txt and 'FATAL:' not in txt,'log':path.name,'log_sha256':sha(path),'warning_count':txt.count('warning:')})
if not all(x['passed'] for x in runs):errors.append('Simulation failed or missing PASS')
(E/'sim-results.json').write_text(json.dumps({'existing_simulations_only':True,'runs':runs,'passed':all(x['passed'] for x in runs),'executions':len(runs)},indent=2)+'\n')
links=0
for f in docs:
 text=f.read_text()
 for label,target in re.findall(r'\[([^\]]*)\]\(([^)]+)\)',text):
  if '://' in target or target.startswith('#'):continue
  target=target.split('#')[0];targetpath=Path(target) if target.startswith('/') else f.parent/target
  if targetpath.resolve()!=(E/'verification.json').resolve() and not targetpath.exists():errors.append(f'Broken link: {f}: {target}')
  links+=1
 if f==spec and re.search(r'\b(?:TODO|TBD)\b',text):errors.append('Spec contains unfinished marker')
result={'passed':not errors,'scope':'Design/docs and pre-existing simulation baseline only; no new functionality verified','checked_baseline_files':checked,'protected_artifacts':len(b['protected']),'changed_baseline_files':changed,'new_spec':str(spec),'local_links_checked':links,'simulation_executions':len(runs),'errors':errors}
(E/'verification.json').write_text(json.dumps(result,indent=2)+'\n')
print(json.dumps(result,indent=2))
raise SystemExit(0 if not errors else 1)
