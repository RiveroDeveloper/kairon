"""Maneja la interfaz en una terminal simulada: `make test-ui`.

Primero repite un recorrido fijo y luego pulsa teclas al azar. Falla si el
programa se cierra solo o si no termina con código 0.
"""
import fcntl, os, pty, random, select, struct, subprocess, sys, tempfile, termios, time

BINARY = sys.argv[1]
SEEDS = [int(s) for s in sys.argv[2:]] or [1, 2, 3, 4]
UP, DOWN, RIGHT, LEFT = "\x1b[A", "\x1b[B", "\x1b[C", "\x1b[D"
ENTER, SAVE, ESCAPE, TAB = "\r", "\x13", "\x1b", "\t"


def session(name, disk, keys):
    master, slave = pty.openpty()
    size = lambda w, h: fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack("HHHH", h, w, 0, 0))
    size(120, 36)
    process = subprocess.Popen([BINARY, disk, "--blocks", "48"], stdin=slave, stdout=slave, stderr=slave,
                               env={**os.environ, "TERM": "xterm-256color"}, start_new_session=True)
    os.close(slave)
    output, history = b"", []

    def drain(seconds):
        nonlocal output
        end = time.time() + seconds
        while time.time() < end and select.select([master], [], [], max(0, end - time.time()))[0]:
            try:
                output = (output + os.read(master, 65536))[-3000:]
            except OSError:
                return

    def check(wanted):
        if process.poll() != wanted:
            sys.exit(f"FAIL  {name}: exit code {process.poll()} after {history[-12:]!r}\n{output.decode(errors='replace')[-1500:]}")

    drain(0.5)
    keys = iter(keys)
    for key in keys:
        history.append(key)
        if isinstance(key, tuple):
            size(*key)
            process.send_signal(28)  # SIGWINCH
        else:
            os.write(master, key.encode())
        drain(0.03)
        if process.poll() == 0:  # Las teclas eligieron /quit: se sigue con el disco reabierto
            os.close(master)
            return session(name, disk, keys)
        check(None)
    for _ in range(20):  # Ctrl+C debe cerrar siempre, esté donde esté
        if process.poll() is None:
            os.write(master, b"\x03")
            drain(0.3)
    try:  # En WSL, soltar un ejecutable de /mnt/c puede tardar unos segundos
        process.wait(30)
    except subprocess.TimeoutExpired:
        pass
    check(0)
    os.close(master)
    print("ok   ", name, flush=True)


def random_keys(seed, count=150):
    r = random.Random(seed)
    names = ["a", "b.txt", "harbor.txt", "tasks.txt", "ñu", ""]
    for _ in range(count):
        n = r.randrange(16)
        if n < 4: yield r.choice([LEFT, RIGHT, UP, DOWN])
        elif n < 6: yield ENTER
        elif n < 8: yield SAVE
        elif n == 8: yield r.choice([ESCAPE, TAB, "\x7f", "\x1b[3~", "/"])
        elif n == 9: yield r.choice([(60, 22), (80, 24), (120, 36), (200, 50), (30, 8)])
        elif n == 10: yield f"\x1b[<{r.choice([0, 35, 64, 65])};{r.randrange(1, 120)};{r.randrange(1, 36)}M"
        elif n < 13: yield r.choice(["x", "ñ", "word ", "\n", "z" * 70, "日本"])
        else:
            yield ESCAPE
            command = r.choice(["new", "open", "delete", "use", "rollback", "gc", "edit", "tour"])
            argument = r.choice(names) if command in ("new", "open", "delete") else r.choice(["", "1", "2", "v3", "99"])
            yield f"/{command} {argument}"
            yield ENTER


with tempfile.TemporaryDirectory() as folder:
    if len(sys.argv) < 3:
        disk = os.path.join(folder, "fixed.img")
        session("creates a file on a fresh disk", disk, [ESCAPE, "/new notes.txt", ENTER, "Hello", SAVE, ENTER, "More ", SAVE])
        session("creates an empty file and leaves", disk, ["/new empty.txt", ENTER, ESCAPE, TAB, TAB, TAB, LEFT])
        session("reopens and deletes", disk, ["/delete notes.txt", ENTER, "/gc", ENTER, "/open empty.txt", ENTER, "/quit", ENTER])
        tour = os.path.join(folder, "tour.img")
        session("follows the tour", tour, [ENTER, ENTER, ENTER, LEFT, LEFT, ENTER, ENTER, SAVE, ENTER, "word ", SAVE, ENTER, ENTER, "/tour", ENTER, ESCAPE])
    for seed in SEEDS:
        session(f"random keys, seed {seed}", os.path.join(folder, f"{seed}.img"), random_keys(seed))
