#!/usr/bin/env python3
"""Rewrites the C++ exception tables of a program that clang built for x86_64-pc-windows-msvc from the version 3 layout (__CxxFrameHandler3, the only one
clang emits) into the compressed version 4 layout of __CxxFrameHandler4 (vcruntime140_1.dll), which MSVC emits since 2019 (docs/WINDOWS.md, "C++
exceptions and RTTI"). Our own tool, from the public descriptions of both layouts; Windows 11's own vcruntime140_1.dll running the result is the check that
the conversion (and our reading of the layout, which winrun's cxx.c shares) is right.

    python tools/fh4conv.py [--continuations] IN.exe MAP OUT.exe

MAP is lld-link's /map of IN.exe: it gives the RVAs of the import thunks __CxxFrameHandler3 and __CxxFrameHandler4 (tests/win/cxxsrc/cxxsup.cpp refers to
the second so that the program has one) and of fh4_space, room in a section of its own where the new tables go. Every function whose unwind information
names __CxxFrameHandler3 gets __CxxFrameHandler4 and a FuncInfo4 of its own. A function keeps every state of its version 3 tables; a catch funclet gets
tables of its own: the states of its catch blocks, numbered from 0 in their order, a state outside them becoming -1, the try blocks inside them, its own
IP-to-state map counted from its start, the catch flag and the frame displacement (dispFrame) its handler entry had. (Version 3 shares one state space
between a function and its funclets; Windows 11's vcruntime140_1.dll unwinds a catch funclet's frame down to -1 and destroyed the function's own objects
twice with shared tables, and lost track of exception objects with the function's whole try block map in a funclet: with tables of their own it prints
exactly what __CxxFrameHandler3 prints, for every case of tests/win/cxxsrc.) The catch funclets keep returning their continuation address (no
continuation addresses in the tables); with --continuations they do what MSVC's do (Graphviz's mingle.exe on this PC: mov rax, 0): each returns the index of its
continuation (its lea rax, [X] becomes mov eax, index), and its handler entry has the continuation addresses, as offsets from the start of the function
whose tables hold it.

The version 4 encoding: a compressed number is n bytes (1 to 4) holding value << n | (2^(n-1) - 1) little-endian, or 0x0F and four bytes; RVAs are four
bytes. FuncInfo4: a header byte (1 catch funclet, 8 an unwind map, 0x10 a try block map, 0x20 /EHs, 0x40 noexcept), the RVAs of the unwind map and the try
block map when present, the RVA of the IP-to-state map, a catch funclet's dispFrame. The unwind map: a count, then per state (number << 2 | kind), where the
number is how many bytes back from this entry the entry of the state it goes to begins (state -1: a place before the first entry; this tool writes
the byte before the map's count, which Windows 11's vcruntime140_1.dll reads as -1, while 0 made it destroy the same object for ever) and the kind 3 (a funclet, whose RVA follows) or 0;
the try block map: a count, then low, high, catch high and the RVA of the handlers (a count, then per handler a header byte: 1 adjectives, 2 a type, 4 a
catch object; the fields present; the funclet's RVA); the IP-to-state map: a count, then per entry the distance from the entry before (the first: from the
function's start) and the state plus one.
"""
import re
import struct
import sys


def enc_u(v):
    """a compressed unsigned number"""
    if v < 0:
        raise ValueError(f"negative number {v}")
    if v < 1 << 7:
        return bytes([v << 1])
    if v < 1 << 14:
        return struct.pack("<H", v << 2 | 1)
    if v < 1 << 21:
        return struct.pack("<I", v << 3 | 3)[:3]
    if v < 1 << 28:
        return struct.pack("<I", v << 4 | 7)
    return b"\x0f" + struct.pack("<I", v)


def enc_i(v):
    return struct.pack("<i", v)


class Image:
    def __init__(self, data):
        self.d = bytearray(data)
        e = struct.unpack_from("<I", self.d, 0x3C)[0]
        assert self.d[e:e + 4] == b"PE\0\0"
        nsec = struct.unpack_from("<H", self.d, e + 6)[0]
        opt = e + 24
        self.secs = []
        so = opt + struct.unpack_from("<H", self.d, e + 20)[0]
        for i in range(nsec):
            name = self.d[so + 40 * i:so + 40 * i + 8].rstrip(b"\0").decode()
            vsize, va, rsize, rptr = struct.unpack_from("<IIII", self.d, so + 40 * i + 8)
            self.secs.append((name, va, vsize, rsize, rptr))
        self.pdata = struct.unpack_from("<II", self.d, opt + 112 + 3 * 8)            # the exception directory

    def off(self, rva):
        for name, va, vs, rs, rp in self.secs:
            if va <= rva < va + rs:
                return rp + rva - va
        raise ValueError(f"RVA {rva:#x} has no file data")

    def u32(self, rva):
        return struct.unpack_from("<I", self.d, self.off(rva))[0]

    def i32(self, rva):
        return struct.unpack_from("<i", self.d, self.off(rva))[0]

    def put(self, rva, data):
        o = self.off(rva)
        self.d[o:o + len(data)] = data


def symbols(map_text):
    """name -> RVA from lld-link's map (the column Rva+Base minus the preferred load address)"""
    base = int(re.search(r"Preferred load address is ([0-9a-fA-F]+)", map_text).group(1), 16)
    out = {}
    for m in re.finditer(r"^\s*[0-9a-fA-F]{4}:[0-9a-fA-F]{8}\s+(\S+)\s+([0-9a-fA-F]{16})", map_text, re.M):
        out.setdefault(m.group(1), int(m.group(2), 16) - base)
    return out


def continuations(img, begin, end, ranges):
    """The continuation addresses a clang catch funclet returns (lea rax, [rip+X] before its epilogue: each X inside the group's functions), in order,
    with the places of those instructions"""
    code = bytes(img.d[img.off(begin):img.off(begin) + (end - begin)])
    found = []
    for k in range(len(code) - 6):
        if code[k:k + 3] == b"\x48\x8d\x05":
            target = begin + k + 7 + struct.unpack_from("<i", code, k + 3)[0]
            if any(lo <= target < hi for lo, hi in ranges):
                found.append((begin + k, target))
    return found


def convert(img, syms, with_continuations=False):
    fh3, fh4, space = syms["__CxxFrameHandler3"], syms["__CxxFrameHandler4"], syms["fh4_space"]
    space_size = 32768
    # every function of .pdata whose handler is __CxxFrameHandler3: (begin, end, the handler RVA's place, the data's place, FuncInfo RVA)
    funcs = []
    prva, psize = img.pdata
    for i in range(psize // 12):
        begin, end, uw = struct.unpack_from("<III", img.d, img.off(prva + 12 * i))
        flags, ncodes = img.d[img.off(uw)] >> 3, img.d[img.off(uw) + 2]
        if not flags & 3 or flags & 4:
            continue
        hplace = uw + 4 + 2 * ((ncodes + 1) & ~1)
        if img.u32(hplace) != fh3:
            continue
        funcs.append((begin, end, hplace, hplace + 4, img.u32(hplace + 4)))
    out = bytearray()

    def here():
        return space + len(out)

    groups = {}
    for f in funcs:
        groups.setdefault(f[4], []).append(f)
    patches = []
    for fi_rva, members in groups.items():
        magic, max_state, uw_rva, ntry, tb_rva, nip, ip_rva, unwind_help, es, ehflags = struct.unpack_from("<IiiIiIiiii", img.d, img.off(fi_rva))
        assert 0x19930520 <= magic <= 0x19930522, f"FuncInfo at {fi_rva:#x}: magic {magic:#x}"
        uw = [struct.unpack_from("<ii", img.d, img.off(uw_rva + 8 * s)) for s in range(max_state)]
        tbs = [struct.unpack_from("<iiiii", img.d, img.off(tb_rva + 20 * t)) for t in range(ntry)]
        ipmap = [struct.unpack_from("<ii", img.d, img.off(ip_rva + 8 * k)) for k in range(nip)]
        catch_of = {}                           # catch funclet begin -> (its try block, its handler's dispFrame)
        for low, high, chigh, nh, hrva in tbs:
            for j in range(nh):
                adj, typ, obj, fn, frame = struct.unpack_from("<IiiIi", img.d, img.off(hrva + 20 * j))
                catch_of[fn] = ((low, high, chigh), frame)
        # --continuations: what MSVC does. A catch funclet returns the index of its continuation (mov eax, i where clang has lea rax, [X]), and the
        # handler entry has the continuation addresses (at most two) as offsets from the start of the function whose tables it is in.
        conts = {}
        if with_continuations:
            ranges = [(b, e) for b, e, *_ in members]
            for begin, end, *_ in members:
                if begin not in catch_of:
                    continue
                found = continuations(img, begin, end, ranges)
                targets = sorted({t for _, t in found}, key=[t for _, t in found].index)
                if not 1 <= len(targets) <= 2:
                    continue
                for at, target in found:
                    img.put(at, bytes([0xB8, targets.index(target), 0, 0, 0, 0x90, 0x90]))       # mov eax, index; two nops
                conts[begin] = targets

        def tables(states, owner):
            """the unwind map, handler arrays and try block map of a state space: the old states listed, renumbered from 0 in that order; a state
            outside it goes to -1. Returns (unwind map RVA or None, try block map RVA or None, old -> new)"""
            new = {old: i for i, old in enumerate(states)}
            uw_at = here() if states else None
            if states:
                body, offs = bytearray(enc_u(len(states))), []
                for i, old in enumerate(states):
                    to, action = uw[old]
                    to = new.get(to, -1)
                    assert to < i, f"state {old} goes to {uw[old][0]}"
                    offs.append(len(body))
                    nxt = offs[i] + 1 if to < 0 else offs[i] - offs[to]       # (state -1: the byte before the map's count)
                    body += enc_u(nxt << 2 | (3 if action else 0)) + (enc_i(action) if action else b"")
                out.extend(body)
            mine = [t for t in tbs if t[0] in new and t[2] in new]
            tb_at = None
            if mine:
                harrays = []
                for low, high, chigh, nh, hrva in mine:
                    harrays.append(here())
                    h = bytearray(enc_u(nh))
                    for j in range(nh):
                        adj, typ, obj, fn, frame = struct.unpack_from("<IiiIi", img.d, img.off(hrva + 20 * j))
                        c = conts.get(fn, [])
                        assert all(t >= owner for t in c), f"a continuation before its function at {owner:#x}"
                        hdr = (1 if adj else 0) | (2 if typ else 0) | (4 if obj else 0) | len(c) << 4
                        h += bytes([hdr]) + (enc_u(adj) if adj else b"") + (enc_i(typ) if typ else b"") + (enc_u(obj) if obj else b"") + enc_i(fn)
                        h += b"".join(enc_u(t - owner) for t in c)
                    out.extend(h)
                tb_at = here()
                t = bytearray(enc_u(len(mine)))
                for (low, high, chigh, nh, hrva), at in zip(mine, harrays):
                    t += enc_u(new[low]) + enc_u(new[high]) + enc_u(new[chigh]) + enc_i(at)
                out.extend(t)
            return uw_at, tb_at, new

        # the function's own states are every state (its catch blocks' ones are never its IP's); a catch funclet's are those of its catch blocks
        parent = next(b for b, *_ in members if b not in catch_of)
        whole = tables(list(range(max_state)), parent)
        for begin, end, hplace, dplace, _ in members:
            catch = catch_of.get(begin)
            if catch:
                (low, high, chigh), frame = catch
                uw_at, tb_at, new = tables([s for s in range(max_state) if high < s <= chigh], begin)
            else:
                uw_at, tb_at, new = whole
            state = -1
            entries = []
            for ip, st in ipmap:
                if ip <= begin:
                    state = st
                elif ip < end:
                    entries.append((ip, st))
            entries.insert(0, (begin, state))
            ip_at = here()
            m = bytearray(enc_u(len(entries)))
            prev = begin
            for ip, st in entries:
                m += enc_u(ip - prev) + enc_u(new.get(st, -1) + 1)
                prev = ip
            out.extend(m)
            fi_at = here()
            hdr = (1 if catch else 0) | (8 if uw_at is not None else 0) | (0x10 if tb_at is not None else 0) | (0x20 if ehflags & 1 else 0) | \
                  (0x40 if ehflags & 4 else 0)
            f = bytes([hdr]) + (enc_i(uw_at) if uw_at is not None else b"") + (enc_i(tb_at) if tb_at is not None else b"") + enc_i(ip_at)
            if catch:
                f += enc_u(catch[1])
            out.extend(f)
            patches.append((hplace, dplace, fi_at))
    assert len(out) <= space_size, f"the version 4 tables need {len(out)} bytes, fh4_space has {space_size}"
    img.put(space, bytes(out))
    for hplace, dplace, fi_at in patches:
        img.put(hplace, struct.pack("<I", fh4))
        img.put(dplace, struct.pack("<I", fi_at))
    return len(funcs), len(groups), len(out), None


def main():
    args = [a for a in sys.argv[1:] if a != "--continuations"]
    if len(args) != 3:
        sys.exit(__doc__.split("\n\n")[1])
    data = open(args[0], "rb").read()
    syms = symbols(open(args[1], encoding="utf-8", errors="replace").read())
    img = Image(data)
    n, g, size, _ = convert(img, syms, "--continuations" in sys.argv)
    open(args[2], "wb").write(bytes(img.d))
    print(f"fh4conv: {n} functions in {g} groups, {size} bytes of version 4 tables")
    return 0


if __name__ == "__main__":
    sys.exit(main())
