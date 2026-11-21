#!/usr/bin/env python3
"""Task3 bounded audit checkpoint. No RF config, IQ DMA, RTL/driver edits or install."""
import datetime,hashlib,json,os,re,subprocess,time
from pathlib import Path
H=Path('/home/wcc/mp_demo/custom_api/MICROPHASE_IQ_TAXI')
R=Path('/home/wcc/wcc_demo/pcie_worktrees/u230-sdr')
E=H/'verification/u230/iqtaxi-integration-20261117/task3'
BASE=R/'verification/u230/evidence/P3/pps-discipline-20261117-093606'
before=json.loads((E/'before.json').read_text())
result={'started_at':datetime.datetime.now(datetime.timezone.utc).isoformat(),'passed':False,'commands':[],
        'checkpoint':'audit and finite-path regression ONLY; full Task3 lifecycle NOT accepted; Task4/5/6 blocked',
        'scope':'read-only board capabilities; no RF configuration, IQ DMA, FPGA/driver/system install or commits'}
def sha(p):
    h=hashlib.sha256()
    with Path(p).open('rb') as f:
        for block in iter(lambda:f.read(1024*1024),b''):h.update(block)
    return h.hexdigest()
def save():(E/'verification.json').write_text(json.dumps(result,indent=2)+'\n')
def run(name,args,env=None,expected=0,timeout=300,cwd=H):
    start=time.monotonic()
    p=subprocess.run(list(map(str,args)),cwd=cwd,env=env,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,timeout=timeout)
    (E/(name+'.log')).write_text(p.stdout)
    result['commands'].append({'name':name,'args':list(map(str,args)),'returncode':p.returncode,'expected_returncode':expected,'elapsed_s':round(time.monotonic()-start,3)})
    save();print(name,p.returncode,flush=True)
    assert p.returncode==expected,p.stdout
    return p.stdout
for variant,count in [('u230-task3',16),('u230-task3-disabled',11)]:
    run('final-build-'+variant,['cmake','--build',H/'build'/variant,'-j8'])
    env=os.environ.copy();env['LD_LIBRARY_PATH']=f'{H}/build/{variant}/src/driver:{H}/build/{variant}/src/core:/usr/local/lib'
    out=run('final-tests-'+variant,['ctest','--test-dir',H/'build'/variant,'--output-on-failure'],env)
    assert f'0 tests failed out of {count}' in out
    run('final-m300-'+variant,[H/'build'/variant/'src/example/m300_discovery_protocol_test'],env)
env=os.environ.copy();env['LD_LIBRARY_PATH']=f'{H}/build/u230-task3/src/driver:{H}/build/u230-task3/src/core:/usr/local/lib'
run('final-repeat-lifecycle-capabilities',['ctest','--test-dir',H/'build/u230-task3','-R','^u230_(stream_lifecycle|device_capabilities)$','--repeat','until-fail:10','--output-on-failure'],env)
inc=['-I.','-Iinclude','-Isrc/driver','-Isrc/driver/M300/noos_ad9361','-Isrc/driver/M300/noos_ad9361/vendor/ad9361','-Isrc/driver/M300/noos_ad9361/vendor/no_os','-I/usr/local/include']
for src in ['src/driver/U230/u230_device_capabilities.cpp','tests/u230_device_capabilities_test.cpp','tests/u230_stream_lifecycle_test.cpp','tests/u230_peripheral_control_test.cpp']:
    run('final-strict-'+Path(src).stem,['c++','-std=c++17','-pthread','-Wall','-Wextra','-Werror','-fsyntax-only','-D__STDC_VERSION__=199901L']+inc+[src])
run('final-driver-ring-tests',['bash',R/'driver/tests/run_rx_ring_tests.sh'])
lib=H/'build/u230-task3-disabled/src/driver/libsdr_driver.so'
assert 'libv3pcie' not in run('final-off-dynamic',['readelf','-d',lib])
assert 'fpga_' not in run('final-off-symbols',['nm','-D','--undefined-only',lib])
run('final-handles-before',['fuser','/dev/v3pcie'],expected=1)
run('final-safe-before',[BASE/'final-state'],env)
run('final-board-compile',['c++','-std=c++17','-Wall','-Wextra','-Werror','-I'+str(H),'-I'+str(H/'include'),E/'board-stream-capabilities.cpp','-L'+str(H/'build/u230-task3/src/driver'),'-L'+str(H/'build/u230-task3/src/core'),'-lsdr_driver','-lsdr_core','-o',E/'board-stream-capabilities'])
ldd=run('final-board-ldd',['ldd',E/'board-stream-capabilities'],env)
assert str(H/'build/u230-task3/src/driver/libsdr_driver.so') in ldd
assert str(H/'build/u230-task3/src/core/libsdr_core.so') in ldd
run('final-board-capabilities',[E/'board-stream-capabilities'],env)
run('final-safe-after',[BASE/'final-state'],env)
run('final-handles-after',['fuser','/dev/v3pcie'],expected=1)
allowed_host={
'include/sdr/api/DeviceCapabilities.hpp','include/sdr/api/U230ControlDevice.hpp',
'src/driver/U230/u230_control_device.cpp','src/driver/U230/u230_device_capabilities.hpp','src/driver/U230/u230_device_capabilities.cpp',
'src/driver/CMakeLists.txt','tests/u230_device_capabilities_test.cpp','tests/u230_peripheral_control_test.cpp',
'docs/U230_DEVICE.md','docs/U230_CAPABILITIES.md','docs/U230_STATUS.md',
'docs/superpowers/plans/2026-11-17-u230-iqtaxi-integration.md','docs/superpowers/specs/2026-11-17-u230-iqtaxi-integration-design.md'}
allowed_fpga={'docs/U230_STATUS.md','docs/superpowers/plans/2026-11-07-u230-sdr-roadmap.md'}
new_host={'include/sdr/api/U230StreamCapabilities.hpp','src/driver/U230/u230_stream_capabilities.hpp','tests/u230_stream_lifecycle_test.cpp'}
result['inputs']={}
for label,root,allow,new_allow in [('host',H,allowed_host,new_host),('fpga',R,allowed_fpga,set())]:
    files=before[label]['files']
    changed=[p for p,v in files.items() if not(root/p).is_file() or sha(root/p)!=v]
    assert set(changed)<=allow,(label,changed)
    current=set(subprocess.check_output(['git','ls-files','--cached','--others','--exclude-standard','-z'],cwd=root).decode().split('\0'))-{''}
    added=current-set(files)
    added={p for p in added if not (label=='host' and p.startswith('verification/u230/iqtaxi-integration-20261117/task3/'))}
    assert added<=new_allow,(label,added)
    assert subprocess.check_output(['git','rev-parse','HEAD'],cwd=root,text=True).strip()==before[label]['head']
    assert subprocess.check_output(['git','branch','--show-current'],cwd=root,text=True).strip()==before[label]['branch']
    run('final-diff-check-'+label,['git','diff','--check'],cwd=root)
    result['inputs'][label]={'baseline_count':len(files),'changed':changed,'added':sorted(added),'unexpected_changes':[],'HEAD_unchanged':True}
for p in ['include/sdr/api/Device.hpp','include/sdr/api/DataStream.hpp']:
    assert sha(H/p)==before['host']['files'][p]
result['old_Device_DataStream_headers_unchanged']=True
for p,digest in json.loads((BASE/'candidate-source-hashes.json').read_text()).items():assert sha(p)==digest,p
assert sha(R/'tight_setup_hold_pins.txt')=='ca9cc0904d340a3296f5ab700d7280819cd71e8b6fde45b2b219aa242f6d87da'
assert sha(BASE/'candidate/candidate.bit')=='4864f538c7dd4937d916dce3798b08ccdc12e0562401f5bb60d345752af2c646'
old=json.loads((BASE/'runtime.json').read_text())
for p,digest in old['libraries'].items():assert sha(p)==digest,p
for tool in old['tools'].values():assert sha(tool['path'])==tool['sha256'],tool['path']
assert sha(old['module']['path'])==old['module']['sha256']
assert Path('/sys/module/v3pcie/srcversion').read_text().strip()==old['module']['srcversion']
for previous in ['task1','task2']:
    prior=json.loads((E.parent/previous/'verification.json').read_text());assert prior['passed']
    for p,digest in prior['artifacts'].items():assert sha(H/p)==digest,p
result['previous_Task1_Task2_runtime_system_and_FPGA_inputs_unchanged']=True
sources=subprocess.check_output(['git','ls-files','--cached','--others','--exclude-standard','--','include','src','tests','docs','CMakeLists.txt','README.md'],cwd=H,text=True).splitlines()
(E/'final-inputs.json').write_text(json.dumps({p:sha(H/p) for p in sources if(H/p).is_file()},indent=2)+'\n')
docs=[H/p for p in sorted(x for x in allowed_host if x.endswith('.md'))]+[R/p for p in sorted(allowed_fpga)]+[E/'README.md',E/'capability-audit.md']
links=0
for path in docs:
    for raw in re.findall(r'\]\(([^)]+)\)',path.read_text()):
        target=raw.split('#',1)[0]
        if not target or '://' in target:continue
        assert (path.parent/target).exists(),(str(path),target)
        links+=1
result['documentation']={'files':len(docs),'local_links_checked':links}
result['artifacts']={str(p):sha(p) for p in [H/'build/u230-task3/src/driver/libsdr_driver.so',H/'build/u230-task3/src/core/libsdr_core.so',H/'build/u230-task3/src/driver/u230_stream_lifecycle_test',H/'build/u230-task3/src/driver/u230_device_capabilities_test',E/'board-stream-capabilities',BASE/'candidate/candidate.bit',Path(old['module']['path'])]}
result['finished_at']=datetime.datetime.now(datetime.timezone.utc).isoformat();result['passed']=True;save()
print('PASS_TASK3_AUDIT_CHECKPOINT — full lifecycle BLOCKED',flush=True)
