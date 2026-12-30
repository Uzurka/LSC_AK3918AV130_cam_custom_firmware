#!/usr/bin/env python3
"""Apply narrowly scoped boot adaptations to the supported new stock APP."""
import re
import sys
from pathlib import Path

VERSION = "6.2802.78.158"


def replace_once(text, old, new, label):
    if text.count(old) != 1:
        raise ValueError(f"{label}: expected exactly one stock anchor")
    return text.replace(old, new, 1)


def adapt_service(text):
    # Retain exact indentation (the stock files use tabs).
    pattern = re.compile(
        r'(?m)^([ \t]+)check_del_recover_file\n'
        r'[ \t]+if test -f "/etc/config/shadow" ;then\n'
        r'[ \t]+rm /etc/config/shadow\n[ \t]+fi\n'
    )
    matches = list(pattern.finditer(text))
    if len(matches) != 1:
        raise ValueError("service.sh: unexpected shadow-deletion block")
    m = matches[0]
    indent = m[1]
    replacement = "\n".join(indent + line for line in [
        "check_del_recover_file",
        "# LSC CFW: preserve the persistent root credential.",
        "# Optional explicit provisioning runs while the SD is still mounted.",
        'if [ -x /usr/sbin/lsc_root_provision.sh ]; then',
        '    /usr/sbin/lsc_root_provision.sh || echo "LSC: root provisioning failed; continuing"',
        "fi",
    ]) + "\n"
    text = text[:m.start()] + replacement + text[m.end():]

    pattern = re.compile(r'(?m)^([ \t]+)echo "start service\.\.\.\.\.\."\n')
    matches = list(pattern.finditer(text))
    if len(matches) != 1:
        raise ValueError("service.sh: unexpected start_service anchor")
    m = matches[0]
    # Do not expose management with a missing or unlocked empty password.
    # Same BusyBox service commands as the existing CFW; no anonymous flag.
    lines = [
        "# LSC CFW: LAN maintenance; never reset or create a default password.",
        'root_kind=$(awk -F: \'$1=="root" && $3=="0" {n++; if ($2=="x") k="shadow"; else if ($2!="" && $2 !~ /^[!*]/) k="direct"} END {if(n==1 && k!="") print k}\' /etc/passwd)',
        'if [ "$root_kind" = shadow ]; then',
        '    root_kind=$(awk -F: \'$1=="root" {n++; if ($2!="" && $2 !~ /^[!*]/ && $2!="x") ok=1} END {if(n==1 && ok) print "direct"}\' /etc/shadow 2>/dev/null)',
        "fi",
        'if [ "$root_kind" = direct ]; then',
        '    if ! pidof telnetd >/dev/null 2>&1; then',
        "        telnetd &",
        "    fi",
        "    if ! netstat -lnt | awk '$4 ~ /:21$/ && $NF == \"LISTEN\" {found=1} END {exit !found}'; then",
        "        tcpsvd 0 21 ftpd -w / -t 1800 &",
        "    fi",
        "else",
        '    echo "LSC: no usable root credential; maintenance listeners not started"',
        "fi",
    ]
    text = text[:m.end()] + "\n".join(m[1] + line for line in lines) + "\n" + text[m.end():]
    return text


def main():
    if len(sys.argv) != 3:
        raise ValueError("usage: patch_stock_variant.py STOCK_TREE PATCHED_TREE")
    stock, patched = map(Path, sys.argv[1:])
    if any((tree / "share/VERSION").read_text().strip() != VERSION
           for tree in (stock, patched)):
        raise ValueError("stock version mismatch")
    if stock.resolve() == patched.resolve():
        raise ValueError("refusing to alter the original extraction")
    changes = []
    for name in ("sbin/service.sh", "sbin/main.sh"):
        src, dst = stock / name, patched / name
        old = src.read_text()
        if name.endswith("/service.sh"):
            new = adapt_service(old)
        else:
            new = replace_once(old, "echo 256 > /proc/sys/vm/min_free_kbytes",
                               "echo 2048 > /proc/sys/vm/min_free_kbytes", name)
        if dst.is_symlink() or dst.read_text() not in (old, new):
            raise ValueError(f"{name}: local modifications; use a fresh FW_DIR")
        changes.append((dst, new))
    for dst, new in changes:
        if dst.read_text() != new:
            dst.write_text(new)
    print(f"LSC boot adaptations applied for stock {VERSION}")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError) as exc:
        sys.exit(f"FATAL: {exc}")
