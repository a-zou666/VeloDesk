"""Native managed lifetime regression; synthetic host only, no OS input/capture."""
import os
from pathlib import Path
import secrets
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
DIRECTORY = ROOT / 'tmp' / ('managed-host-' + secrets.token_hex(6))
DIRECTORY.mkdir()
HOST = ROOT / 'build/native/apps/windows-host/rdpplus-media-test-host.exe'
FLAGS = subprocess.CREATE_NO_WINDOW


def launch(name, parent, valid=True):
    directory = DIRECTORY / name
    directory.mkdir()
    config = directory / 'host.conf'
    config.write_text('http://127.0.0.1:1\n' + ('a' * 43 if valid else 'invalid') + '\n')
    process = subprocess.Popen([str(HOST), str(config), '--managed-parent', str(parent)],
                               creationflags=FLAGS, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return directory, process


def ready(directory, process):
    for _ in range(200):
        status = directory / 'host-status.txt'
        if status.exists() and status.read_text().strip() == 'waiting':
            assert process.poll() is None
            assert 'TEST FIXTURE:' in (directory / 'rdpplus-host.exe.log').read_text()
            return
        assert process.poll() is None, f'Host exited before ready: {process.returncode}'
        time.sleep(0.05)
    raise AssertionError('Host never became ready')


def cleanup(process):
    if process.poll() is None:
        process.kill()
        process.wait(timeout=10)


directory, process = launch('stop file with spaces', os.getpid())
try:
    ready(directory, process)
    (directory / 'stop').write_text('stop')
    assert process.wait(timeout=15) == 0
    assert (directory / 'host-status.txt').read_text().strip() == 'stopped'
finally:
    cleanup(process)

parent = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)'], creationflags=FLAGS)
directory, process = launch('parent exit', parent.pid)
try:
    ready(directory, process)
    parent.terminate()
    parent.wait(timeout=10)
    assert process.wait(timeout=15) == 0
    assert not (directory / 'stop').exists()
    assert (directory / 'host-status.txt').read_text().strip() == 'stopped'
finally:
    cleanup(process)
    cleanup(parent)

directory, process = launch('invalid config', os.getpid(), valid=False)
try:
    assert process.wait(timeout=15) == 1
    assert 'Invalid host.conf' in (directory / 'rdpplus-host.exe.log').read_text()
    assert not (directory / 'host-status.txt').exists()
finally:
    cleanup(process)

print('PASS: managed stdout/stderr logging, paths with spaces, stop file, parent death and startup failure; synthetic host, no actual elevation.')
print('Fixture:', DIRECTORY.relative_to(ROOT))
