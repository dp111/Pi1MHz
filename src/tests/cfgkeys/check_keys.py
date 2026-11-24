#!/usr/bin/env python3
"""Every Pi1MHz.cfg key the firmware reads must be in src/config_keys.c, and
every key there must be read somewhere and described in
docs/user/configuration.md.  Helper 1's editor is built from that table, so
this is what keeps the editor complete as keys are added.

Usage: check_keys.py <src dir>

Keys the firmware reads, found by:
  - every string literal passed as the key to config_get, config_get_uint,
    config_get_bool or config_get_flag;
  - the literal key arguments of the wrappers in WRAPPERS;
  - "<name>_addr" for every row of the emulator table in Pi1MHz.c, and for
    each literal passed to config_emulator_override.
A config_get* call whose key is not a literal must be listed in INDIRECT
(file, the call's text) with the keys it can read; an unlisted one fails,
naming the line, so a new indirect read cannot slip past.
"""
import os
import re
import sys

READERS = r"config_get(?:_uint|_bool|_flag)?"
# Wrappers that take key names: function -> its parameters that are keys.
WRAPPERS = {
    "wifi_copy_cmdline_prop": (2, 3),     # (dest, size, primary_key, fallback_key)
    "wifi_load_ipv4_prop": (2, 3),        # (dest, size, key, fallback)
}
# Reads whose key is computed: (file, text of the key argument) -> keys.
# A family (a prefix ending in '_') is read with any suffix; families are
# KEY_FAMILY rows, not pages of the editor, which shows the ones the file has
# on its "Other keys" page.
INDIRECT = {
    ("config.c", "key"): [],          # the store's own readers: their caller's key
    ("settings_helper.c", "sh_name(item)"): [],   # helper 1: any key, to compare with the file
    ("teletext_emulator.c", "names[i]"):
        ["teletext_server1", "teletext_server2", "teletext_server3", "teletext_server4"],
    ("serial_modem.c", "key"): ["modem_phone_"],          # modem_phone_<1-99>
    ("wifi/wifi.c", "key"): [],                           # inside wifi_load_ipv4_prop
    ("wifi/wifi.c", "fallback"): [],                      # inside wifi_load_ipv4_prop
    ("wifi/wifi.c", "primary_key"): [],                   # inside wifi_copy_cmdline_prop
    ("wifi/wifi.c", "fallback_key"): [],                  # inside wifi_copy_cmdline_prop
}
SKIP_DIRS = {"tests", "lwip", "mbedtls", "tinyusb", "libsmb2", "cJSON", "fatfs",
             "build", "uzlib", "fastsid"}


def strip_comments(text):
    """Blank out comments, keep strings and line numbers."""
    out, i, n = [], 0, len(text)
    while i < n:
        c = text[i]
        if text.startswith("//", i):
            j = text.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i)); i = j
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append(re.sub(r"[^\n]", " ", text[i:j])); i = j
        elif c in "\"'":
            j = i + 1
            while j < n and text[j] != c:
                j += 2 if text[j] == "\\" else 1
            out.append(text[i:j + 1]); i = j + 1
        else:
            out.append(c); i += 1
    return "".join(out)


def call_args(text, start):
    """The argument texts of the call whose '(' is at start."""
    depth, args, cur, i = 0, [], [], start
    while i < len(text):
        c = text[i]
        if c == '"':
            j = i + 1
            while text[j] != '"':
                j += 2 if text[j] == "\\" else 1
            cur.append(text[i:j + 1]); i = j + 1; continue
        if c == "(":
            depth += 1
            if depth > 1:
                cur.append(c)
        elif c == ")":
            depth -= 1
            if depth == 0:
                args.append("".join(cur).strip())
                return args
            cur.append(c)
        elif c == "," and depth == 1:
            args.append("".join(cur).strip()); cur = []
        else:
            cur.append(c)
        i += 1
    return args


def literal(arg):
    m = re.fullmatch(r'"([^"\\]*)"', arg)
    return m.group(1) if m else None


def main():
    src = os.path.abspath(sys.argv[1])
    root = os.path.dirname(src)
    read = {}            # lower-case key -> (spelling, where)
    families = set()
    errors = []

    def add(key, where):
        read.setdefault(key.lower(), (key, where))

    for dirpath, dirnames, filenames in os.walk(src):
        dirnames[:] = [d for d in dirnames if d not in SKIP_DIRS]
        for fn in filenames:
            if not fn.endswith((".c", ".h")):
                continue
            path = os.path.join(dirpath, fn)
            rel = os.path.relpath(path, src).replace(os.sep, "/")
            text = strip_comments(open(path, encoding="latin-1").read())
            for m in re.finditer(r"\b(" + READERS + r")\s*\(", text):
                line = text.count("\n", 0, m.start()) + 1
                before = text[max(0, m.start() - 40):m.start()]
                # a declaration or definition, not a call
                if re.search(r"(const\s+char\s*\*|bool|uint32_t|void)\s*$", before):
                    continue
                args = call_args(text, m.end() - 1)
                if not args:
                    continue
                key = literal(args[0])
                if key is not None:
                    add(key, "%s:%d" % (rel, line))
                    continue
                known = INDIRECT.get((rel, args[0]))
                if known is None:
                    errors.append("%s:%d: %s(%s): the key is not a literal. Use a literal, "
                                  "or list this read in INDIRECT in %s with the keys it reads"
                                  % (rel, line, m.group(1), args[0], os.path.relpath(__file__, root)))
                    continue
                for k in known:
                    if k.endswith("_"):
                        families.add(k)
                    else:
                        add(k, "%s:%d" % (rel, line))
            for fname, idxs in WRAPPERS.items():
                for m in re.finditer(r"\b" + fname + r"\s*\(", text):
                    args = call_args(text, m.end() - 1)
                    if len(args) <= max(idxs) or "const char" in args[max(idxs)]:
                        continue                            # the definition
                    line = text.count("\n", 0, m.start()) + 1
                    for i in idxs:
                        if args[i] == "NULL":
                            continue
                        key = literal(args[i])
                        if key is None:
                            errors.append("%s:%d: %s with a key that is not a literal" % (rel, line, fname))
                        else:
                            add(key, "%s:%d" % (rel, line))
            for m in re.finditer(r"\bconfig_emulator_override\s*\(", text):
                args = call_args(text, m.end() - 1)
                key = literal(args[0]) if args else None
                if key is not None:
                    add(key + "_addr", rel)

    # the emulator table: config_emulator_override(emulator[i].name, ...)
    pi = strip_comments(open(os.path.join(src, "Pi1MHz.c"), encoding="latin-1").read())
    m = re.search(r"emulator_list\s+emulator\s*\[\s*\]\s*=\s*\{(.*?)\n\};", pi, re.S)
    if not m:
        errors.append("Pi1MHz.c: emulator table not found")
    else:
        names = re.findall(r'\{\s*"([^"]+)"\s*,', m.group(1))
        if len(names) < 15:
            errors.append("Pi1MHz.c: only %d emulators found in the table" % len(names))
        for n in names:
            add(n + "_addr", "Pi1MHz.c emulator table")

    # the table
    tab = strip_comments(open(os.path.join(src, "config_keys.c"), encoding="latin-1").read())
    table = {}
    for m in re.finditer(r"^\s*KEY_(?:FLAG|PRESENT|NUM|INT|CHOICE|TEXT|SECRET|IPV4)\s*\(\s*\w+\s*,\s*\"([^\"]+)\"|"
                         r"^\s*KEY_ADDR\s*\(\s*\"([^\"]+)\"", tab, re.M):
        k = m.group(1) or m.group(2)
        if k.lower() in table:
            errors.append("config_keys.c: %s twice" % k)
        table[k.lower()] = k
    fams = {m.group(1).lower() for m in re.finditer(r'^\s*KEY_FAMILY\s*\(\s*"([^"]+)"', tab, re.M)}
    for f in sorted(families):
        if f.lower() not in fams:
            errors.append("config_keys.c has no KEY_FAMILY row for the %s keys" % f)
    for f in sorted(fams - {x.lower() for x in families}):
        errors.append("config_keys.c has a KEY_FAMILY row for %s, which nothing reads" % f)
    if len(table) < 50:
        errors.append("config_keys.c: only %d rows parsed - has the row format changed?" % len(table))

    for low, (k, where) in sorted(read.items()):
        if low not in table:
            errors.append("%s reads '%s', which is not in src/config_keys.c: add its row "
                          "(helper 1's editor is built from that table)" % (where, k))
        elif table[low] != k:
            errors.append("'%s' is spelt '%s' in config_keys.c" % (k, table[low]))
    for low, k in sorted(table.items()):
        if low not in read:
            errors.append("config_keys.c has '%s', which nothing in src/ reads: remove the row" % k)

    doc = open(os.path.join(root, "docs", "user", "configuration.md"), encoding="utf-8").read()
    documented = {d.lower() for d in re.findall(r"`([A-Za-z0-9_]+)(?:=[^`]*)?`", doc)}
    for low, k in sorted(table.items()):
        if low not in documented:
            errors.append("docs/user/configuration.md does not describe '%s' (as `%s`)" % (k, k))
    for f in sorted(families):
        if not re.search(r"`" + re.escape(f), doc):
            errors.append("docs/user/configuration.md does not describe the %s keys" % f)

    if errors:
        print("\n".join("FAIL " + e for e in errors))
        print("%d problem(s)" % len(errors))
        return 1
    print("%d keys read, %d in the table, all in the docs; families: %s"
          % (len(read), len(table), ", ".join(sorted(families)) or "none"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
