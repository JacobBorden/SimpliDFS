#!/usr/bin/env python3
"""Run the wrapper's readiness and cleanup logic without FUSE or network access."""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser()
parser.add_argument('--source', type=Path, default=Path(__file__).resolve().parents[1]
                    / 'run_fuse_concurrency_test_wrapper.sh')
source = parser.parse_args().source.read_text()
cleanup = source[source.index('cleanup_and_exit() {'):source.index('# Start Metaserver\n')]
init = source[source.index('# Start Metaserver\n'):source.index('echo "INFO: Attempting to start Metaserver')]
ready = source[source.index('echo "INFO: Waiting for Metaserver'):source.index('# Start Storage Nodes')]
registration = source[source.index('done\n', source.index('CURRENT_NODE_PID=$!')) + len('done\n'):
                      source.index('# Start FUSE adapter')]

# Only synthetic child IDs exist here. Intercept every signal and mount operation.
setup = r'''set -euo pipefail
BASE_TMP_DIR=$1
dead_pid=$2
VAR_DIR=$BASE_TMP_DIR
MOUNT_POINT="$BASE_TMP_DIR/mount"
METASERVER_LOG="$BASE_TMP_DIR/meta"
FUSE_ADAPTER_STDOUT_LOG="$BASE_TMP_DIR/adapter"
FUSE_ADAPTER_PID=999
METASERVER_PORT=50505
NUM_NODES=3
NODE_START_PORT=50010
NODE_WRAPPER_PIDS=()
NODE_WRAPPER_PID_FILES=()
NODE_WRAPPER_LOGS=()
sleep() { :; }
nc() { return 0; }
ps() { return 0; }
kill() {
    if [[ "$1" == -0 ]]; then
        [[ "$2" != "$dead_pid" ]]
    else
        echo "stop $1"
    fi
}
wait() { echo "reap $1"; }
fusermount3() { return 0; }
fusermount() { return 0; }
umount() { return 0; }
'''
nodes = r'''
NODE_WRAPPER_PIDS=(102 103 104)
NODE_WRAPPER_PID_FILES=(node1.pid node2.pid node3.pid)
NODE_WRAPPER_LOGS=("$BASE_TMP_DIR/node")
echo node-diagnostic > "$BASE_TMP_DIR/node"
'''
start = setup + cleanup + init + 'METASERVER_PID=101\n' + ready + nodes
script = start + registration + '''
echo adapter-ready
cleanup_and_exit 0
'''
rows = [f'NodeWrapper{i}|127.0.0.1:{50010+i}|1|2|1\n' for i in (1, 2, 3)]
marker = 'DIAGNOSTIC: Entering while(true) accept loop.\n'
noise = 'Sent registration confirmation to node NodeWrapper1\n' * 3

for case, log, registry, dead in [
    ('foreign listener', noise, rows, ''),
    ('missing registry', marker, [], ''),
    ('unexpected error', marker, [], ''),
    ('duplicate', marker + noise, rows[:2] + rows[:1], ''),
    ('wrong port', marker + noise, rows[:2] + [rows[2].replace('50013', '50011')], ''),
    ('offline', marker + noise, rows[:2] + [rows[2][:-2] + '0\n'], ''),
    ('exited child', marker + noise, rows, '103'),
    ('complete without console confirmations', marker, rows, ''),
]:
    with tempfile.TemporaryDirectory(prefix='wrapper-startup-') as tmp:
        base = Path(tmp)
        (base / 'meta').write_text(log)
        if registry:
            (base / 'node_registry.dat').write_text(''.join(registry))
        body = start + 'false\n' if case == 'unexpected error' else script
        result = subprocess.run(['bash', '-c', body, 'fixture', tmp, dead],
                                cwd=base, capture_output=True, text=True, timeout=5)
        success = case == 'complete without console confirmations'
        assert result.returncode == (0 if success else 1), (case, result.stdout, result.stderr)
        assert ('adapter-ready' in result.stdout) == success, (case, result)
        assert 'unbound variable' not in result.stderr and not base.exists(), (case, result)
        children = [101] if case == 'foreign listener' else [101, 102, 103, 104]
        for action in ['stop', 'reap']:
            actual = [int(line.split()[1]) for line in result.stdout.splitlines()
                      if line.startswith(action + ' ')]
            assert sorted(actual) == children, (case, result)
        if not success:
            assert log.strip() in result.stdout, case
            if len(children) > 1:
                assert 'node-diagnostic' in result.stdout, case
        print('PASS', case)
