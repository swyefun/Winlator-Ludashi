#!/usr/bin/env python3
"""Convert Android packed relocations (DT_ANDROID_RELR, 0x6fffe000) to standard
DT_RELA R_AARCH64_RELATIVE entries so the library loads on old bionic linkers
(Android 8.x) that ignore the RELR tags.

Usage: fix_relr.py <file-or-dir> [...]
Rewrites ELF64 files in place; non-ELF and files without RELR are skipped.
"""
import os, struct, sys

DT_NULL = 0
DT_BIND_NOW = 24
DT_RELA = 7
DT_RELASZ = 8
DT_RELAENT = 9
DT_ANDROID_RELR = 0x6fffe000
DT_ANDROID_RELRSZ = 0x6fffe001
DT_ANDROID_RELRENT = 0x6fffe003
R_AARCH64_RELATIVE = 1027
PT_LOAD = 1
PT_DYNAMIC = 2
PF_W = 2


def convert(path):
    data = bytearray(open(path, 'rb').read())
    if len(data) < 64 or data[:4] != b'\x7fELF' or data[4] != 2 or data[5] != 1:
        return None
    e_phoff, = struct.unpack_from('<Q', data, 0x20)
    e_phentsize, e_phnum = struct.unpack_from('<HH', data, 0x36)
    phdrs = []
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        if off + 56 > len(data):
            return None
        p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align = \
            struct.unpack_from('<IIQQQQQQ', data, off)
        phdrs.append(dict(hdr_off=off, type=p_type, flags=p_flags, offset=p_offset,
                          vaddr=p_vaddr, filesz=p_filesz, memsz=p_memsz, align=p_align))
    dyn = next((p for p in phdrs if p['type'] == PT_DYNAMIC), None)
    if dyn is None:
        return None
    dyn_off, dyn_size = dyn['offset'], dyn['filesz']
    entries = []
    for o in range(dyn_off, dyn_off + dyn_size, 16):
        tag, val = struct.unpack_from('<qQ', data, o)
        if tag == DT_NULL:
            break
        entries.append((o, tag, val))
    tags = {t: (o, v) for o, t, v in entries}
    if DT_ANDROID_RELR not in tags:
        return None
    rela_vaddr = tags.get(DT_RELA, (None, None))[1]
    rela_sz = tags.get(DT_RELASZ, (None, 0))[1]
    relr_vaddr = tags[DT_ANDROID_RELR][1]
    relr_sz = tags[DT_ANDROID_RELRSZ][1]
    relr_ent = tags.get(DT_ANDROID_RELRENT, (None, 8))[1] or 8
    if relr_ent != 8 or relr_sz % 8:
        raise RuntimeError('unexpected RELRENT %d' % relr_ent)

    def v2o(v):
        for p in phdrs:
            if p['type'] == PT_LOAD and p['vaddr'] <= v < p['vaddr'] + p['filesz']:
                return p['offset'] + (v - p['vaddr'])
        raise RuntimeError('vaddr %#x not in any LOAD' % v)

    relr_off = v2o(relr_vaddr)
    relr = struct.unpack_from('<%dQ' % (relr_sz // 8), data, relr_off)
    targets = []
    where = 0
    for e in relr:
        if (e & 1) == 0:
            targets.append(e)
            where = e + 8
        else:
            # RELR bitmap uses bits 1..63 (63 slots); bit 63 is the last slot,
            # range(1,63) drops it (e.g. libfreetype GOT 0xb2ee8 -> t1cid_driver_class).
            for j in range(1, 64):
                if (e >> j) & 1:
                    targets.append(where + (j - 1) * 8)
            where += 63 * 8
    if not targets:
        return None
    new_relas = bytearray()
    for a in targets:
        o = v2o(a)
        addend, = struct.unpack_from('<Q', data, o)
        # ELF64 r_info = (sym << 32) | type; sym=0, type=R_AARCH64_RELATIVE
        new_relas += struct.pack('<QQq', a, R_AARCH64_RELATIVE, addend)

    old_relas = bytes(data[v2o(rela_vaddr):v2o(rela_vaddr) + rela_sz]) if rela_vaddr else b''
    table = old_relas + bytes(new_relas)
    table += b'\0' * ((8 - len(table) % 8) % 8)

    # Append RELA table in a new read-only PT_LOAD at end of file and move the
    # program header table (plus one new entry) to after it.
    while len(data) % 0x1000:
        data.append(0)
    new_off = len(data)
    max_end = max(p['vaddr'] + p['memsz'] for p in phdrs if p['type'] == PT_LOAD)
    new_vaddr = (max_end + 0xfff) & ~0xfff
    data += table
    while len(data) % 8:
        data.append(0)
    new_phoff = len(data)
    new_phdrs = bytearray()
    for p in phdrs:
        new_phdrs += struct.pack('<IIQQQQQQ', p['type'], p['flags'], p['offset'],
                                 p['vaddr'], p['vaddr'], p['filesz'], p['memsz'], p['align'])
    new_phdrs += struct.pack('<IIQQQQQQ', PT_LOAD, 4, new_off, new_vaddr, new_vaddr,
                             len(table), len(table), 0x1000)
    data += new_phdrs
    struct.pack_into('<Q', data, 0x20, new_phoff)
    struct.pack_into('<H', data, 0x38, len(phdrs) + 1)

    # update dynamic tags
    if DT_RELA in tags:
        struct.pack_into('<qQ', data, tags[DT_RELA][0], DT_RELA, new_vaddr)
        struct.pack_into('<qQ', data, tags[DT_RELASZ][0], DT_RELASZ, len(table))
        if DT_RELAENT in tags:
            struct.pack_into('<qQ', data, tags[DT_RELAENT][0], DT_RELAENT, 24)
        # turn the three RELR tags into harmless DT_BIND_NOW entries instead of
        # leaving unknown-tag values pointing at nothing
        struct.pack_into('<qQ', data, tags[DT_ANDROID_RELR][0], DT_BIND_NOW, 0)
        struct.pack_into('<qQ', data, tags[DT_ANDROID_RELRSZ][0], DT_BIND_NOW, 0)
        if DT_ANDROID_RELRENT in tags:
            struct.pack_into('<qQ', data, tags[DT_ANDROID_RELRENT][0], DT_BIND_NOW, 0)
    else:
        # no DT_RELA present: reuse the three now-unused RELR tag slots
        if DT_ANDROID_RELRENT not in tags or DT_ANDROID_RELRSZ not in tags:
            raise RuntimeError('no RELR tag slots to repurpose')
        struct.pack_into('<qQ', data, tags[DT_ANDROID_RELR][0], DT_RELA, new_vaddr)
        struct.pack_into('<qQ', data, tags[DT_ANDROID_RELRSZ][0], DT_RELASZ, len(table))
        struct.pack_into('<qQ', data, tags[DT_ANDROID_RELRENT][0], DT_RELAENT, 24)

    tmp = path + '.relrfix'
    with open(tmp, 'wb') as f:
        f.write(data)
    os.replace(tmp, path)
    return len(targets)


def main(argv):
    total_files = total_relocs = 0
    paths = argv[1:]
    for arg in paths:
        if os.path.isdir(arg):
            files = []
            for root, _, names in os.walk(arg):
                for n in names:
                    files.append(os.path.join(root, n))
        else:
            files = [arg]
        for p in files:
            if os.path.islink(p) or not os.path.isfile(p):
                continue
            try:
                n = convert(p)
            except Exception as ex:
                print('ERROR %s: %s' % (p, ex), file=sys.stderr)
                return 1
            if n:
                total_files += 1
                total_relocs += n
                print('fixed %s (%d relocs)' % (p, n))
    print('TOTAL: %d files, %d relocs' % (total_files, total_relocs))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
