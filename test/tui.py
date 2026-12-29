"""A terminal small enough to read, taken from pgptui's tests."""
import codecs, fcntl, os, pty, re, select, struct, termios, time

class Tui:
    """Just enough of an xterm to know what is on the screen."""
    ROWS, COLS = 40, 120

    last = None

    def __init__(self, argv, env, wait=None):
        Tui.last = self
        self.pid, self.fd = pty.fork()
        if not self.pid:
            time.sleep(0.2)                                 # let the parent set the size
            os.execve(argv[0], argv, env)
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack("HHHH", self.ROWS, self.COLS, 0, 0))
        self.raw = self.pending = ""
        self.dec = codecs.getincrementaldecoder("utf-8")("replace")
        self.y = self.x = 0
        self.lo, self.hi = 0, self.ROWS - 1
        self.g = [self.blank() for _ in range(self.ROWS)]
        self.alt = None
        if wait:
            self.wait(wait)

    def blank(self):
        return [" "] * self.COLS

    def scroll(self, n, top=None):
        top = self.lo if top is None else top
        for _ in range(abs(n)):
            if n > 0:
                del self.g[top]; self.g.insert(self.hi, self.blank())
            else:
                del self.g[self.hi]; self.g.insert(top, self.blank())

    def down(self):
        if self.y == self.hi: self.scroll(1)
        elif self.y < self.ROWS - 1: self.y += 1

    def feed(self, d):
        self.raw += d
        s = self.pending + d
        self.pending = ""
        i = 0
        while i < len(s):
            c = s[i]
            if c == "\x1b":
                m = re.compile(r"\x1b(?:\[([?>=]?)([0-9;]*)[ -/]*([@-~])|\][^\x07\x1b]*(?:\x07|\x1b\\)|[()][A-Z0-9]|[=>78MDEc])").match(s, i)
                if not m:
                    if len(s) - i < 200:
                        self.pending = s[i:]
                        return
                    i += 1
                    continue
                i = m.end()
                if m[0] == "\x1bM":
                    if self.y == self.lo: self.scroll(-1)
                    else: self.y -= 1
                elif m[3]:
                    self.csi(m[1], [int(p or 0) for p in m[2].split(";")], m[3])
                continue
            i += 1
            if c == "\n": self.down()
            elif c == "\r": self.x = 0
            elif c == "\b": self.x = max(0, self.x - 1)
            elif c == "\t": self.x = min(self.COLS - 1, (self.x // 8 + 1) * 8)
            elif c >= " ":
                if self.x >= self.COLS: self.x = 0; self.down()
                self.g[self.y][self.x] = self.last = c
                self.x += 1

    def csi(self, priv, p, c):
        n, r = p[0] or 1, self.g[self.y]
        x = min(self.x, self.COLS - 1)
        if priv:
            if p[0] == 1049 and c == "h" and not self.alt:
                self.alt = (self.g, self.y, self.x); self.g = [self.blank() for _ in range(self.ROWS)]
            elif p[0] == 1049 and c == "l" and self.alt:
                self.g, self.y, self.x = self.alt; self.alt = None
        elif c in "Hf": self.y, self.x = min(n, self.ROWS) - 1, (p[1] or 1) - 1 if len(p) > 1 else 0
        elif c == "A": self.y = max(0, self.y - n)
        elif c == "B": self.y = min(self.ROWS - 1, self.y + n)
        elif c == "C": self.x = min(self.COLS - 1, self.x + n)
        elif c == "D": self.x = max(0, x - n)
        elif c == "G": self.x = n - 1
        elif c == "d": self.y = min(n, self.ROWS) - 1
        elif c == "K":
            a, b = {0: (x, self.COLS), 1: (0, x + 1), 2: (0, self.COLS)}[p[0]]
            r[a:b] = " " * (b - a)
        elif c == "J":
            if p[0] == 0: r[x:] = " " * (self.COLS - x)
            for y in range(self.y + 1 if p[0] == 0 else 0, self.y if p[0] == 1 else self.ROWS): self.g[y] = self.blank()
        elif c == "X": r[x:x + n] = " " * len(r[x:x + n])
        elif c == "P": del r[x:x + n]; r += " " * (self.COLS - len(r))
        elif c == "@": r[x:x] = " " * n; del r[self.COLS:]
        elif c == "L": self.scroll(-n, self.y)
        elif c == "M": self.scroll(n, self.y)
        elif c == "S": self.scroll(n)
        elif c == "T": self.scroll(-n)
        elif c == "r": self.lo, self.hi, self.y, self.x = n - 1, (p[1] if len(p) > 1 else self.ROWS) - 1, 0, 0
        elif c == "b":
            for _ in range(n): r[self.x] = self.last; self.x += 1

    def read(self, t):
        if not select.select([self.fd], [], [], t)[0]:
            return False
        try:
            self.feed(self.dec.decode(os.read(self.fd, 65536)))
        except OSError:
            return False
        return True

    def text(self):
        return "\n".join("".join(r).rstrip() for r in self.g)

    def settle(self, first=0.4):
        got = self.read(first)
        while got:
            got = self.read(0.08)

    def wait(self, pat, timeout=25):
        end = time.time() + timeout
        self.settle(0.05)
        while not re.search(pat, self.text(), re.S):
            if time.time() > end:
                raise AssertionError(f"timeout waiting for {pat!r}; screen:\n{self.text()}")
            self.settle(0.1)
        return self.text()

    def send(self, s, pat=None):
        self.settle(0.02)
        self.raw = ""
        os.write(self.fd, s.encode())
        self.settle()
        return self.wait(pat) if pat else None

    def gone(self, pat, timeout=25):
        end = time.time() + timeout
        while re.search(pat, self.text(), re.S):
            if time.time() > end:
                raise AssertionError(f"still there: {pat!r}; screen:\n{self.text()}")
            self.settle(0.1)

    def close(self):
        """Quits and returns the exit code."""
        for k in "q", "q", "Q", "y":
            try:
                os.write(self.fd, k.encode())
            except OSError:
                break
            self.settle(0.2)
        end = time.time() + 15
        while time.time() < end:
            p, st = os.waitpid(self.pid, os.WNOHANG)
            if p:
                os.close(self.fd)
                return os.waitstatus_to_exitcode(st)
            self.settle(0.1)
        os.kill(self.pid, 9)
        os.waitpid(self.pid, 0)
        raise AssertionError("did not quit; screen:\n" + self.text())
