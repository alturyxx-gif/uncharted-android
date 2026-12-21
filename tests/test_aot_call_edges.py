import json
import subprocess
import sys
from pathlib import Path


def test_sampled_call_edges_select_only_dominant_targets(tmp_path):
    log = tmp_path / 'edges.log'
    log.write_text('# sampled call edges\n' + 'D 100 110 200\n' * 40 +
                   'D 100 120 200\n' * 20 + 'I 300 310 400\n' * 90 +
                   'I 300 310 500\n' * 10 + 'I 600 610 700\n' * 50 +
                   'I 600 610 800\n' * 50 + 'I 900 910 a00\n' * 5)
    script = Path(__file__).resolve().parents[1] / 'android/scripts/aot/analyze_call_edges.py'
    output = tmp_path / 'profile'
    subprocess.run([sys.executable, str(script), str(log), str(output)], check=True)
    assert (output / 'direct-targets.txt').read_text() == '100 200 60\n'
    assert (output / 'indirect-targets.txt').read_text() == '310 400 # 90/100 samples\n'
    report = json.loads((output / 'edges.json').read_text())
    assert report['direct_samples'] == 60
    assert report['indirect_samples'] == 205
    assert len(report['specialized_sites']) == 1
