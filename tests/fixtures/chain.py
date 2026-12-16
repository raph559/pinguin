import os, signal, socket, sys, threading
# Garry's Mod's browser chain (build 306), without the game. A launcher P, with IO threads and a launcher thread from
# before its forks, forks a worker C1 that waits for the renderers, then, in C1's reply turn, starts a zygote Z (exec).
# P's launcher thread asks Z for RENDERERS renderers; Z forks each, never execing them, and answers P with its pid. A
# renderer (zygote.c: three threads, its IO thread in epoll without a timeout) talks to its own IO thread of P ROUNDS
# times and feeds C1; from the third round on, P's IO thread waits until the launcher has Z's answer, as a browser
# waits for "renderer launched". With two renderers, the second starts while the first waits for its fourth answer,
# talks to P, and only then does the first go on. ZFD: a renderer also waits on a pipe Z can write. STOP: P ends the
# renderers with SIGTERM; Z reaps them. Writes after each fork stay private to both sides. WINDOW: P's IO thread
# hands each ping to P's window thread over a socket pair inside P and answers only once the window replied, as a
# graphics client does; the renderer's byte to C1 can then make C1 ready while P is halfway.
ZFD = os.environ.get('CHAIN_ZFD') == '1'
STOP = os.environ.get('CHAIN_STOP') == '1'
RENDERERS = int(os.environ.get('CHAIN_RENDERERS', '1'))
WINDOW = os.environ.get('CHAIN_WINDOW') == '1'
ROUNDS = 5
ZYGOTE = os.environ.get('CHAIN_ZYGOTE', '/tmp/chain-zygote')  # selftest/chain_zygote.c, a position-independent program

s6c, s6g = socket.socketpair(socket.AF_UNIX, socket.SOCK_STREAM)
pairs = [socket.socketpair(socket.AF_UNIX, socket.SOCK_STREAM) for _ in range(RENDERERS)]
s7p, s7z = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
ctl_r, ctl_w = os.pipe()
win_io, win_side = socket.socketpair(socket.AF_UNIX, socket.SOCK_STREAM)
win_lock = threading.Lock()  # one drawing at a time: with two renderers both IO threads share the window's socket
started = threading.Event()
launched = [threading.Event() for _ in range(RENDERERS)]
talked = [threading.Event() for _ in range(RENDERERS)]
renderer, errors = [], []
mine = bytearray(b'p' * 65536)

def guarded(work, *arguments):  # a thread's failure fails the run
    def run():
        try:
            work(*arguments)
        except BaseException as e:
            errors.append(f'{work.__name__}{arguments}: {e!r}')
    return threading.Thread(target=run)

def io(k):  # P's IO thread for renderer k
    s14p = pairs[k][0]
    started.wait()
    for i in range(ROUNDS):
        assert s14p.recv(16) == b'ping%d' % i, (k, i)
        if WINDOW:
            with win_lock:
                win_io.sendall(b'%d' % i)
                assert win_io.recv(16) == b'drew %d' % i, (k, i)
        if i == 2:
            assert launched[k].wait(60), f'renderer {k} never known as launched'
        if k == 0 and i == 3 and RENDERERS > 1:
            assert talked[1].wait(60), 'the second renderer never talked'
        s14p.sendall(b'pong%d' % i)
    if STOP:
        assert s14p.recv(16) == b'stay'
    talked[k].set()

def window():  # P's window thread: draws what the IO thread hands it
    for _ in range(ROUNDS * RENDERERS):
        i = int(win_side.recv(16))
        win_side.sendall(b'drew %d' % i)

def launcher():  # P's launcher thread: asks the zygote for each renderer and waits for its pid
    started.wait()
    for k in range(RENDERERS):
        s7p.send(b'fork')
        renderer.append(int(s7p.recv(16)))
        launched[k].set()

threads = [guarded(io, k) for k in range(RENDERERS)] + [guarded(launcher)] + ([guarded(window)] if WINDOW else [])
for t in threads: t.start()
c1 = os.fork()
if not c1:  # the worker: a startup byte from P, then one byte per round from the renderers
    os.close(ctl_w)
    mine[0:4] = b'cccc'
    code = 0 if os.read(ctl_r, 2) == b'go' else 2
    got = b''
    while len(got) < ROUNDS * RENDERERS:
        piece = s6c.recv(16)
        if not piece:
            break
        got += piece
    if got != b'm' * ROUNDS * RENDERERS: code = 3
    if mine[0:4] != b'cccc' or mine[4:8] != b'pppp': code = 4
    os._exit(code)
os.close(ctl_r)
for s in [s7z, s6g] + [g for _, g in pairs]: s.set_inheritable(True)
z = os.fork()
if not z:
    os.execv(ZYGOTE, [ZYGOTE, str(s7z.fileno()), str(s6g.fileno()), str(int(ZFD)), str(int(STOP)), str(ROUNDS)] +
             [str(g.fileno()) for _, g in pairs])
for s in [s7z, s6g] + [g for _, g in pairs]: s.close()
mine[4:8] = b'PPPP'
started.set()
os.write(ctl_w, b'go')
for t in threads: t.join()
assert not errors, errors
if STOP:
    for pid in renderer: os.kill(pid, signal.SIGTERM)
reaped = s7p.recv(64)
assert reaped == b'reaped' + (b' 15' if STOP else b' 100') * RENDERERS, reaped
assert os.waitpid(c1, 0) == (c1, 0), 'worker'
assert os.waitpid(z, 0) == (z, 0), 'zygote'
assert mine[0:4] == b'pppp' and mine[4:8] == b'PPPP', bytes(mine[0:8])
print('chain ok', int(ZFD), int(STOP), RENDERERS, int(WINDOW))
