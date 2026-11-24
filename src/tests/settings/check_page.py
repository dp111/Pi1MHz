#!/usr/bin/env python3
"""Page 1 of 6502code.bin, helper 1, on a 6502 (py65), against the real
settings_helper.c (built with stubs.c as a shared library).

The 6502 writes its command block through the services port (&FCA6-&FCAA),
the library answers as the Pi would, and the page prints the text and reads
keys.  Checked: the block it sends (command, key, the text window's width),
that it prints exactly the text up to &FF, that it goes round until the Pi
says leave, puts *FX4 and *FX229 back, and returns as every helper does
(through &FC88 with X=&FF); and that with no answer it gives up and says so.

   check_page.py 6502code.bin libsettings.so
"""
import ctypes
import sys
from py65.devices.mpu6502 import MPU

OSASCI, OSRDCH, OSWRCH, OSBYTE, SELECT = 0xFFE3, 0xFFE0, 0xFFEE, 0xFFF4, 0xFC88
PORT = 0xFCA6                      # services port: +0..2 address, +3 data, +4 command

fails = 0


def check(ok, what):
    global fails
    print(("  ok: " if ok else "  FAIL: ") + what)
    fails += 0 if ok else 1


class Port:
    """The services port as the 6502 sees it, in front of the C library."""

    def __init__(self, lib, answer=True):
        self.lib, self.answer = lib, answer
        self.addr = 0
        self.block = {}
        self.blocks = []           # (cmd, key, width-1) per command
        self.text = b""
        self.result = 0

    def write(self, a, v):
        r = a - PORT
        if r in (0, 1, 2):
            shift = 8 * r
            self.addr = (self.addr & ~(0xFF << shift)) | (v << shift)
        elif r == 3:
            self.block[self.addr] = v
            self.addr += 1
        elif r == 4:
            base = 0xFF0000 | (v << 8)
            blk = [self.block.get(base + i, 0) for i in range(3)]
            self.blocks.append(tuple(blk))
            if not self.answer:
                self.result = 0xFF    # nobody claims it: the byte echoed, busy
                return
            buf = ctypes.create_string_buffer(8192)
            n = ctypes.c_int()
            self.result = self.lib.sim_command(blk[0], blk[1], blk[2], buf, 8192, ctypes.byref(n))
            self.text = buf.raw[:n.value]

    def read(self, a):
        r = a - PORT
        if r == 3:
            off = self.addr - 0xDA0000
            self.addr += 1
            return self.text[off] if 0 <= off < len(self.text) else 0xFF
        if r == 4:
            return self.result & 0xFF
        return 0


def run(page, lib, keys, answer=True, width=40, fx4=0, fx229=0, patch_timeout=None):
    mem = bytearray(0x10000)
    mem[0xFD00:0xFE00] = page
    if patch_timeout is not None:
        i = page.find(bytes([0xA9, 48]))        # LDA #48: the timeout's count
        mem[0xFD00 + i + 1] = patch_timeout
    for a in (OSASCI, OSRDCH, OSWRCH, OSBYTE):
        mem[a] = 0x60
    mem[0x01FE], mem[0x01FF] = 0x12, 0x34      # a return address for the RTS
    cpu = MPU(memory=mem, pc=0xFD00)
    cpu.sp = 0xFD
    port = Port(lib, answer)
    out, keys, fx = bytearray(), list(keys), {4: fx4, 229: fx229}
    fxlog = []
    for _ in range(3000000):
        pc = cpu.pc
        if pc == SELECT:
            return dict(out=bytes(out), x=cpu.x, blocks=port.blocks, fx=fx, fxlog=fxlog,
                        keys_left=len(keys))
        if pc in (OSWRCH, OSASCI):
            out.append(cpu.a)
            if pc == OSASCI and cpu.a == 13:
                out.append(10)
        elif pc == OSRDCH:
            if not keys:
                return None
            k = keys.pop(0)
            cpu.a = k
            cpu.p &= ~1
        elif pc == OSBYTE:
            if cpu.a in (4, 229):
                old = fx[cpu.a]
                fx[cpu.a] = cpu.x
                fxlog.append((cpu.a, cpu.x))
                cpu.x = old
            elif cpu.a == 160:
                var = {8: 0, 10: width - 1}
                cpu.x = var.get(cpu.x, 0)
        op = mem[pc]
        operand = mem[pc + 1] | (mem[pc + 2] << 8)
        # absolute loads and stores of the port
        if op in (0xAD, 0xAE, 0xAC) and PORT <= operand <= PORT + 5:
            v = port.read(operand)
            mem[operand] = v
        store = op in (0x8D, 0x8E, 0x8C) and PORT <= operand <= PORT + 5
        cpu.step()
        if store:
            port.write(operand, mem[operand])
    return None


def main(binpath, libpath):
    page = open(binpath, "rb").read()[0x100:0x200]
    lib = ctypes.CDLL(libpath)
    lib.sim_command.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_char_p,
                                ctypes.c_int, ctypes.POINTER(ctypes.c_int)]
    lib.sim_init()
    lib.sim_live_cfg(b"wifi_ssid=HomeNet\n")

    r = run(page, lib, [ord('x')])
    check(r is not None, "status, then a key: the page returns")
    if r:
        check(r["blocks"] == [(120, 0, 39), (121, ord('x'), 39)],
              "it sends start, then the key, with the window width less one: %r" % r["blocks"])
        check(b"IP       192.168.0.42 (DHCP)" in r["out"] and b"\xff" not in r["out"],
              "it prints the status page, and not the &FF that ends it")
        check(r["x"] == 0xFF, "it leaves through &FC88 with X=&FF")
        check(r["fx"] == {4: 0, 229: 0} and r["fxlog"][:2] == [(4, 1), (229, 1)],
              "*FX4,1 and *FX229,1 while it runs, put back after")

    r = run(page, lib, [ord('x')], width=20, fx4=2, fx229=7)
    check(r is not None and r["blocks"][0] == (120, 0, 19), "a 20 column window: width 19 sent")
    check(r is not None and r["fx"] == {4: 2, 229: 7}, "*FX4 and *FX229 put back as they were (2, 7)")

    lib.sim_card_text.restype = ctypes.c_char_p
    lib.sim_card(b"SCSIJUKE=2\n")
    r = run(page, lib, [ord('E'), 0x8A, 13, ord('S'), 27])
    check(r is not None and r["keys_left"] == 0, "the editor: E, cursor down, RETURN, S, ESC")
    if r:
        check(bytes([22, 7]) in r["out"] and bytes([31, 0, 23]) in r["out"],
              "it prints the editor's MODE 7 and its rows (VDU 31 with zeros)")
    card = lib.sim_card_text()
    check(card == b"SCSIJUKE=2\nusb_mode=device\n", "the card after the save: %r" % card)

    r = run(page, lib, [], answer=False, patch_timeout=1)
    check(r is not None and b"No answer from the Pi" in r["out"] and r["x"] == 0xFF,
          "no answer (a kernel without the service): it says so and returns")
    if r:
        check(r["fx"] == {4: 0, 229: 0}, "... with *FX4 and *FX229 put back")

    print("HELPER 1 PAGE TESTS PASSED" if not fails else "%d failures" % fails)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1], sys.argv[2]))
