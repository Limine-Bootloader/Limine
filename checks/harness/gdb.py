import os
import re
import socket
import time


class HeldProcessors:
    """Keeps some of a machine's processors from running for as long as the
    check wants, through QEMU's GDB stub: the other ones run on."""

    def __init__(self, machine, held):
        path = os.path.join(machine.sockdir, 'gdb')
        machine.hmp(f'gdbserver unix:{path},server=on,wait=off')
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.settimeout(30 * machine.timeout_scale)
        self.sock.connect(path)
        self._ask(b'qSupported:multiprocess+;vContSupported+')
        # Attaching stops them all.
        self._ask(b'?')
        count = len(re.findall('CPU #', machine.hmp('info cpus')))
        running = [n for n in range(count) if n not in held]
        self._send(b'vCont' + b''.join(b';c:p1.%x' % (n + 1) for n in running))
        # A machine that is stopped drops the keys pressed, and the stub does not
        # answer once it runs.
        deadline = time.monotonic() + 30 * machine.timeout_scale
        while 'running' not in machine.hmp('info status'):
            if time.monotonic() > deadline:
                raise TimeoutError('the machine stays stopped')
            time.sleep(0.05)

    def _send(self, packet):
        self.sock.sendall(b'$%s#%02x' % (packet, sum(packet) & 0xff))

    def _answer(self):
        got = b''
        while not re.search(rb'\$[^#]*#..', got):
            chunk = self.sock.recv(4096)
            if not chunk:
                raise ConnectionError('the GDB stub is gone')
            got += chunk
        self.sock.sendall(b'+')

    def _ask(self, packet):
        self._send(packet)
        self._answer()

    def release(self):
        self.sock.sendall(b'\x03')
        self._answer()
        self._send(b'vCont;c')
