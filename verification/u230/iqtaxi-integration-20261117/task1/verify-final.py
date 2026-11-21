from pathlib import Path
import datetime
import hashlib
import json
import os
import subprocess
import time

ROOT = Path(__file__).resolve().parents[4]
EVIDENCE = Path(__file__).resolve().parent
FPGA = Path('/home/wcc/wcc_demo/pcie_worktrees/u230-sdr')
BASE = FPGA / 'verification/u230/evidence/P3/pps-discipline-20261117-093606'
results = {'started_at': datetime.datetime.now(datetime.timezone.utc).isoformat(),
           'commands': [], 'scope': 'Task 1 only; no installation, RF, IQ DMA or bit programming.'}

def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()

def run(name, args, env=None, expected=0):
    start = time.monotonic()
    proc = subprocess.run(args, cwd=ROOT, env=env, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, text=True, timeout=180)
    (EVIDENCE / (name + '.log')).write_text(proc.stdout)
    results['commands'].append({'name': name, 'args': args, 'returncode': proc.returncode,
                                'expected_returncode': expected,
                                'elapsed_s': time.monotonic() - start})
    (EVIDENCE / 'verification.json').write_text(json.dumps(results, indent=2) + '\n')
    print(name, 'returncode=', proc.returncode, flush=True)
    if proc.returncode != expected:
        print(proc.stdout)
        raise RuntimeError(name + ' failed')
    return proc.stdout

for variant, count in [('u230-integration', 14), ('u230-disabled', 10)]:
    run('final-build-' + variant, ['cmake', '--build', 'build/' + variant, '-j4'])
    env = os.environ.copy()
    env['LD_LIBRARY_PATH'] = (f'{ROOT}/build/{variant}/src/driver:'
                              f'{ROOT}/build/{variant}/src/core:/usr/local/lib')
    text = run('final-ctest-' + variant,
               ['ctest', '--test-dir', 'build/' + variant, '--output-on-failure'], env)
    assert f'0 tests failed out of {count}' in text
    run('final-m300-protocol-' + variant,
        [str(ROOT / 'build' / variant / 'src/example/m300_discovery_protocol_test')], env)

env = os.environ.copy()
env['LD_LIBRARY_PATH'] = (f'{ROOT}/build/u230-integration/src/driver:'
                          f'{ROOT}/build/u230-integration/src/core:/usr/local/lib')
run('final-device-handles-before', ['fuser', '/dev/v3pcie'], env, 1)
run('final-safe-before', [str(BASE / 'final-state')], env)
run('final-board-factory', [str(EVIDENCE / 'factory-board-probe')], env)
run('final-safe-after', [str(BASE / 'final-state')], env)
run('final-device-handles-after', ['fuser', '/dev/v3pcie'], env, 1)
run('final-ldd', ['ldd', str(EVIDENCE / 'factory-board-probe')], env)

lib = ROOT / 'build/u230-disabled/src/driver/libsdr_driver.so'
dynamic = run('final-off-dynamic', ['readelf', '-d', str(lib)])
symbols = run('final-off-symbols', ['nm', '-D', '--undefined-only', str(lib)])
assert 'libv3pcie' not in dynamic and 'fpga_' not in symbols
for source in ['src/driver/U230/u230_discovery.cpp', 'src/driver/U230/u230_device_impl.cpp',
               'tests/u230_device_factory_test.cpp']:
    run('final-strict-' + Path(source).stem,
        ['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-fsyntax-only', '-I.', '-Iinclude',
         '-I/usr/local/include', '-DIQTAXI_TEST_U230_ENABLED=1', source])

before = json.loads((EVIDENCE / 'before.json').read_text())
allowed_changes = {
    'include/sdr/api/DeviceProfile.hpp', 'include/sdr/api/U230ControlDevice.hpp',
    'src/driver/CMakeLists.txt', 'src/driver/device.cpp',
    'src/driver/U230/u230_control_device.cpp', 'README.md', 'docs/U230_STATUS.md',
    'docs/superpowers/plans/2026-11-17-u230-iqtaxi-integration.md',
    'docs/superpowers/specs/2026-11-17-u230-iqtaxi-integration-design.md'
}
changed = [p for p, old in before['inputs'].items() if not (ROOT / p).is_file() or sha(ROOT / p) != old]
assert set(changed) <= allowed_changes, changed
for rel in ['include/sdr/api/Device.hpp', 'include/sdr/api/DataStream.hpp']:
    assert sha(ROOT / rel) == before['inputs'][rel]
results['existing_inputs'] = {'before_count': len(before['inputs']), 'changed': changed,
                              'unexpected_changes': [], 'Device_and_streamer_headers_unchanged': True}
fpga_inputs = json.loads((BASE / 'candidate-source-hashes.json').read_text())
fpga_bad = [p for p, old in fpga_inputs.items() if sha(p) != old]
assert not fpga_bad, fpga_bad
results['fpga_inputs_unchanged'] = len(fpga_inputs)
results['bit_sha256'] = sha(BASE / 'candidate/candidate.bit')
assert results['bit_sha256'] == '4864f538c7dd4937d916dce3798b08ccdc12e0562401f5bb60d345752af2c646'
assert sha(FPGA / 'tight_setup_hold_pins.txt') == 'ca9cc0904d340a3296f5ab700d7280819cd71e8b6fde45b2b219aa242f6d87da'
# The former tested host libraries/programs remain untouched in the original build.
old_runtime = json.loads((BASE / 'runtime.json').read_text())
for path, digest in old_runtime['libraries'].items():
    assert sha(path) == digest, path
for tool in old_runtime['tools'].values():
    assert sha(tool['path']) == tool['sha256'], tool['path']
assert sha(old_runtime['module']['path']) == old_runtime['module']['sha256']
assert Path('/sys/module/v3pcie/srcversion').read_text().strip() == old_runtime['module']['srcversion']
results['prior_runtime_unchanged'] = True
results['git_heads'] = {}
for repo in [ROOT, FPGA]:
    proc = subprocess.run(['git', 'diff', '--check'], cwd=repo, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, text=True)
    assert proc.returncode == 0, proc.stdout
    results['git_heads'][str(repo)] = subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=repo, text=True).strip()
assert results['git_heads'][str(ROOT)] == before['head']
assert results['git_heads'][str(FPGA)] == 'd221881db973cfbc601739271c9c7c080c8e74cf'
paths = subprocess.check_output(['git', 'ls-files', '--cached', '--others', '--exclude-standard', '--',
                                'include', 'src', 'tests', 'docs', 'CMakeLists.txt', 'README.md'], cwd=ROOT, text=True).splitlines()
inputs = {p: sha(ROOT / p) for p in paths if (ROOT / p).is_file()}
(EVIDENCE / 'final-inputs.json').write_text(json.dumps(inputs, ensure_ascii=False, indent=2) + '\n')
results['artifacts'] = {str(p.relative_to(ROOT)): sha(p) for p in [
    ROOT / 'build/u230-integration/src/driver/libsdr_driver.so',
    ROOT / 'build/u230-integration/src/core/libsdr_core.so',
    ROOT / 'build/u230-integration/src/driver/u230_device_factory_test',
    ROOT / 'build/u230-disabled/src/driver/libsdr_driver.so', EVIDENCE / 'factory-board-probe']}
results['passed'] = True
results['finished_at'] = datetime.datetime.now(datetime.timezone.utc).isoformat()
(EVIDENCE / 'verification.json').write_text(json.dumps(results, indent=2) + '\n')
print('PASS_TASK1_FINAL_VERIFICATION', flush=True)
