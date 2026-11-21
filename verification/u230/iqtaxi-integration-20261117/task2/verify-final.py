from pathlib import Path
import datetime,hashlib,json,os,re,subprocess,time
H=Path(__file__).resolve().parents[4]
E=Path(__file__).resolve().parent
R=Path('/home/wcc/wcc_demo/pcie_worktrees/u230-sdr')
BASE=R/'verification/u230/evidence/P3/pps-discipline-20261117-093606'
before=json.loads((E/'before.json').read_text())
result={'started_at':datetime.datetime.now(datetime.timezone.utc).isoformat(),'passed':False,'commands':[],
        'scope':'Task2 host RF/time/reference; no IQ DMA/RF enable, FPGA/driver/system install or commits.'}
def sha(p):
    h=hashlib.sha256()
    with Path(p).open('rb') as f:
        for block in iter(lambda:f.read(1024*1024),b''):h.update(block)
    return h.hexdigest()
def save(): (E/'verification.json').write_text(json.dumps(result,indent=2)+'\n')
def run(name,args,env=None,expected=0,timeout=240,cwd=H):
    start=time.monotonic();p=subprocess.run(list(map(str,args)),cwd=cwd,env=env,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,timeout=timeout)
    (E/(name+'.log')).write_text(p.stdout)
    result['commands'].append(dict(name=name,args=list(map(str,args)),returncode=p.returncode,expected_returncode=expected,elapsed_s=round(time.monotonic()-start,3)))
    save();print(name,p.returncode,flush=True)
    assert p.returncode==expected,p.stdout
    return p.stdout
for variant,count in [('u230-task2',15),('u230-task2-disabled',10)]:
    run('final-build-'+variant,['cmake','--build',H/'build'/variant,'-j8'])
    env=os.environ.copy();env['LD_LIBRARY_PATH']=f'{H}/build/{variant}/src/driver:{H}/build/{variant}/src/core:/usr/local/lib'
    out=run('final-tests-'+variant,['ctest','--test-dir',H/'build'/variant,'--output-on-failure'],env)
    assert f'0 tests failed out of {count}' in out
    run('final-m300-'+variant,[H/'build'/variant/'src/example/m300_discovery_protocol_test'],env)
env=os.environ.copy();env['LD_LIBRARY_PATH']=f'{H}/build/u230-task2/src/driver:{H}/build/u230-task2/src/core:/usr/local/lib'
run('final-repeat-capabilities',['ctest','--test-dir',H/'build/u230-task2','-R','^u230_device_capabilities$','--repeat','until-fail:10','--output-on-failure'],env)
inc=['-I.', '-Iinclude','-Isrc/driver','-Isrc/driver/M300/noos_ad9361','-Isrc/driver/M300/noos_ad9361/vendor/ad9361','-Isrc/driver/M300/noos_ad9361/vendor/no_os','-I/usr/local/include']
for src in ['src/driver/U230/u230_device_impl.cpp','src/driver/U230/u230_device_capabilities.cpp','src/driver/U230/u230_ad9361_controller.cpp','tests/u230_device_capabilities_test.cpp','tests/u230_device_factory_test.cpp']:
    run('final-strict-'+Path(src).stem,['c++','-std=c++17','-Wall','-Wextra','-Werror','-fsyntax-only','-D__STDC_VERSION__=199901L','-DIQTAXI_TEST_U230_ENABLED=1']+inc+[src])
lib=H/'build/u230-task2-disabled/src/driver/libsdr_driver.so'
assert 'libv3pcie' not in run('final-off-dynamic',['readelf','-d',lib])
assert 'fpga_' not in run('final-off-symbols',['nm','-D','--undefined-only',lib])
run('final-device-handles-before',['fuser','/dev/v3pcie'],env,expected=1)
run('final-safe-before',[BASE/'final-state'],env)
run('final-board-compile',['c++','-std=c++17','-Wall','-Wextra','-Werror','-I'+str(H/'include'),E/'board-capabilities.cpp','-L'+str(H/'build/u230-task2/src/driver'),'-L'+str(H/'build/u230-task2/src/core'),'-lsdr_driver','-lsdr_core','-Wl,-rpath,'+str(H/'build/u230-task2/src/driver')+':'+str(H/'build/u230-task2/src/core'),'-o',E/'board-capabilities-final'])
run('final-runtime-ldd',['ldd',E/'board-capabilities-final'],env)
run('final-board-capabilities',[E/'board-capabilities-final'],env)
run('final-safe-after',[BASE/'final-state'],env)
run('final-device-handles-after',['fuser','/dev/v3pcie'],env,expected=1)
allowed_host={
'README.md','include/sdr/api/DeviceProfile.hpp','include/sdr/api/U230Ad9361.hpp','include/sdr/api/U230ControlDevice.hpp',
'src/driver/CMakeLists.txt','src/driver/U230/u230_ad9361_controller.cpp','src/driver/U230/u230_ad9361_controller.hpp',
'src/driver/U230/u230_control_device.cpp','src/driver/U230/u230_device_impl.cpp','src/driver/U230/u230_device_impl.hpp',
'docs/U230_DEVICE.md','docs/U230_RF_STREAM.md','docs/U230_STATUS.md',
'docs/superpowers/plans/2026-11-17-u230-iqtaxi-integration.md','docs/superpowers/specs/2026-11-17-u230-iqtaxi-integration-design.md','tests/u230_device_factory_test.cpp'}
allowed_fpga={'docs/U230_STATUS.md','docs/superpowers/plans/2026-11-07-u230-sdr-roadmap.md'}
result['inputs']={}
for label,root,allow in [('host',H,allowed_host),('fpga',R,allowed_fpga)]:
    files=before[label]['files'];changed=[p for p,v in files.items() if not(root/p).is_file() or sha(root/p)!=v]
    assert set(changed)<=allow,(label,changed)
    assert subprocess.check_output(['git','rev-parse','HEAD'],cwd=root,text=True).strip()==before[label]['head']
    assert subprocess.check_output(['git','branch','--show-current'],cwd=root,text=True).strip()==before[label]['branch']
    run('final-diff-check-'+label,['git','diff','--check'],cwd=root)
    result['inputs'][label]={'baseline_count':len(files),'changed':changed,'unexpected_changes':[],'HEAD_unchanged':True}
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
# Task1 libraries and all archived Task1 files remain untouched as well.
task1=json.loads((E.parent/'task1/verification.json').read_text())
for p,digest in task1['artifacts'].items():assert sha(H/p)==digest,p
result['previous_runtime_Task1_and_FPGA_inputs_unchanged']=True
sources=subprocess.check_output(['git','ls-files','--cached','--others','--exclude-standard','--','include','src','tests','docs','CMakeLists.txt','README.md'],cwd=H,text=True).splitlines()
(E/'final-inputs.json').write_text(json.dumps({p:sha(H/p) for p in sources if(H/p).is_file()},indent=2)+'\n')
docs=[H/p for p in ['README.md','docs/U230_CAPABILITIES.md','docs/U230_DEVICE.md','docs/U230_RF_STREAM.md','docs/U230_STATUS.md','docs/superpowers/plans/2026-11-17-u230-iqtaxi-integration.md','docs/superpowers/specs/2026-11-17-u230-iqtaxi-integration-design.md']]+[R/p for p in allowed_fpga]+[E/'README.md']
links=0
for path in docs:
    for raw in re.findall(r'\]\(([^)]+)\)',path.read_text()):
        target=raw.split('#',1)[0]
        if not target or '://' in target:continue
        assert (path.parent/target).exists(),(str(path),target)
        links+=1
result['documentation']={'files':len(docs),'local_links_checked':links}
result['artifacts']={str(p):sha(p) for p in [H/'build/u230-task2/src/driver/libsdr_driver.so',H/'build/u230-task2/src/core/libsdr_core.so',H/'build/u230-task2/src/driver/u230_device_capabilities_test',E/'board-capabilities-final',BASE/'candidate/candidate.bit',Path(old['module']['path'])]}
result['finished_at']=datetime.datetime.now(datetime.timezone.utc).isoformat();result['passed']=True;save();print('PASS_TASK2_FINAL_VERIFICATION',flush=True)
