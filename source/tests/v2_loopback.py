"""Loopback integration test. Run from the repository root with Python 3."""
import json
import os
from pathlib import Path
import select
import socket
import struct
import subprocess
import tempfile
import time

HOST = '127.0.0.1'
EXE = Path('build/ucrt64/backend/bin/backend/backend.exe').resolve()


def read_exact(sock, size):
    data = b''
    while len(data) < size:
        chunk = sock.recv(size - len(data))
        if not chunk:
            raise EOFError('connection closed')
        data += chunk
    return data


def test(control, devices):
    buffers = {s: bytearray() for s in devices}
    commands = []
    epoch = 'loopback'

    def request(action, token, **params):
        data = json.dumps(dict(kind='request', id=token, action=action,
                               scope_epoch=epoch, params=params)).encode()
        control.sendall(struct.pack('!I', len(data)) + data)

    def wait(match):
        deadline = time.monotonic() + 6
        last = None
        while time.monotonic() < deadline:
            for s in select.select([control, *devices], [], [], .2)[0]:
                if s is control:
                    size, = struct.unpack('!I', read_exact(s, 4))
                    last = json.loads(read_exact(s, size))
                    if match(last):
                        return last
                    continue
                buf = buffers[s]
                buf.extend(read_exact(s, 1))
                if len(buf) < 19 or buf[-19:-12] != b'AT+\0V2C':
                    continue
                frame = buf[-19:]
                buf.clear()
                assert frame[16:] == b'EAT'
                op = frame[7] - 48
                commands.append((devices.index(s), op, frame[11]))
                s.sendall(b'AT+\0V2RS' + frame[8:11] + bytes([op]) +
                          struct.pack('<f', 10 if op == 4 else 0) + b'EAT')
        raise AssertionError((last, commands))

    ends = []
    for i, dev in enumerate(devices):
        name = 'DSS-TEST-%06d' % (101 + i)
        dev.sendall(b'UUID' + name.encode().ljust(32, b'\0') + b'EAT')
        d = wait(lambda e: e.get('event') == 'sensor_uuid' and
                 e['data']['ip'] == dev.getsockname()[0])['data']
        ends.append(dict(ip=d['ip'], session=str(d['session_id']),
                         uuid6=d['uuid_suffix'], identity=d['uuid_display']))
    entry = dict(channel=5, actual_meters=10.25, coord_meters=10.25,
                 query_meters=10, offset_meters=.25, uuid6='000101', updated_at='test')
    request('set_project_scope', 'scope', project='test', epoch=epoch,
            members=[e['identity'] for e in ends], snapshot=dict(entries=[entry]))
    assert wait(lambda e: e.get('id') == 'scope')['status'] == 'ok'
    print('sensor registration and project ready')

    def measure(token, ch=4, reverse=False, calibration=False, reject=False):
        commands.clear()
        request('uwb_v2', token, source=ends[int(reverse)], target=ends[int(not reverse)],
                channel=ch, calibration=calibration, n=1, f=5, t=10)
        d = wait(lambda e: e.get('event') == 'uwb_v2' and e['data']['token'] == token)['data']
        if reject:
            assert d['status'] == 10 and not any(c[1] == 4 for c in commands), d
            return
        assert d['status'] == 4 and d['raw_distance'] == 10 and d['channel'] == ch, d
        assert d['scope_epoch'] == epoch and d['backend_event_ms'] > 0, d
        assert d['self_addr'] == int(ends[int(reverse)]['uuid6'], 16), d
        assert d['target_addr'] == int(ends[int(not reverse)]['uuid6'], 16), d
        assert d['calibration_mode'] == calibration and d['calibrated'] == (ch == 5 and not calibration), d
        assert d['distance'] == (10.25 if ch == 5 and not calibration else 10), d
        assert commands[-1] == (int(reverse), 4, 1), commands

    measure('cold')
    assert [c[1] for c in commands] == [1, 2, 1, 3, 4], commands
    measure('warm')
    assert len(commands) == 1
    measure('swap', reverse=True)
    assert [c[1] for c in commands] == [2, 3, 4]
    for ch in (5, 1, 2, 3, 7):
        measure('channel%d' % ch, ch)
        assert commands[:2] == [(0, 2, ch), (1, 3, ch)], commands
    measure('invalid', 6, reject=True)
    measure('unexpected-cal', 5, calibration=True, reject=True)
    for active in (True, False):
        token = 'mode' + str(active)
        request('set_uwb_calibration_mode', token, active=active, ttl_ms=60000)
        response = wait(lambda e: e.get('id') == token)
        assert response['status'] == 'ok', response
        if active:
            measure('ordinary-in-cal', 5, reject=True)
        measure('sample' + token, 5, calibration=active)
    commands.clear()
    epoch = 'free'
    request('set_project_scope', 'free', project='', epoch=epoch, members=[])
    assert wait(lambda e: e.get('id') == 'free')['status'] == 'ok'
    request('uwb_v2', 'free-pair', source=ends[0], target=ends[1],
            channel=4, calibration=False, n=3, f=5, t=10)
    result = wait(lambda e: e.get('event') == 'uwb_v2' and e['data']['token'] == 'free-pair')['data']
    assert result['status'] == 4 and result['scope_epoch'] == epoch, result
    for i in range(2):
        assert [op for dev, op, n in commands if dev == i][:2] == [5, 1], commands
    assert commands[-1] == (0, 4, 3), commands
    print('V2 cold/warm/swap, six channels, mode isolation, raw/compensated, release and free mode passed')


def main():
    reservations = [socket.socket() for _ in range(3)]
    env = dict(os.environ)
    for key, sock in zip(('CONTROL', 'SENSORS', 'UWB'), reservations):
        sock.bind((HOST, 0))
        env['BACKEND_' + key + '_BIND_IP'] = HOST
        env['BACKEND_' + key + '_PORT'] = str(sock.getsockname()[1])
    ctrl, sensor, _ = [s.getsockname() for s in reservations]
    for s in reservations:
        s.close()
    with tempfile.TemporaryDirectory(dir='build') as work:
        proc = subprocess.Popen([EXE, '--service'], env=env, cwd=work, stdout=subprocess.DEVNULL)
        try:
            deadline = time.monotonic() + 8
            while True:
                try:
                    control = socket.create_connection(ctrl, 3)
                    break
                except OSError:
                    if proc.poll() is not None or time.monotonic() > deadline:
                        raise
            with control, socket.create_connection(sensor, 3, ('127.0.0.2', 0)) as a, \
                    socket.create_connection(sensor, 3, ('127.0.0.3', 0)) as b:
                test(control, [a, b])
        finally:
            proc.terminate()
            proc.wait(timeout=5)


if __name__ == '__main__':
    main()
