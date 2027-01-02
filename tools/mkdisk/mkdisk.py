#!/usr/bin/env python3
"""Makes a Minimal-OS drive (MinimaFS) out of a folder, for files that are too many or too
large for the system's ISO, such as a game:

  tools/mkdisk/mkdisk.py FOLDER game.img             the folder's contents, and 1 GB free
  tools/mkdisk/mkdisk.py FOLDER game.img --free 20G
  tools/mkdisk/mkdisk.py --put name=FOLDER game.img  as /name on the drive; more than once

An installed Minimal-OS mounts it as 1:/ when it starts; a live one with `mount sata0 1`.
It has to be a SATA or NVMe disk. QEMU gets it with
  -drive file=game.img,format=raw,if=none,id=game -device ahci,id=sata -device ide-hd,drive=game,bus=sata.0
docs/storage-and-packages.md has more.

Nothing but the image is written. See src/impl/filesystem/minimafs.c for the format.
"""
import argparse
import os
import re
import sys
import time

BLOCK = 4096
NAME_MAX, ENTRIES_MAX, PARTS_MAX, DATA_MAX = 255, 32768, 1536, 0xFFFF0000
PIECE = 4 << 20


class Folder:
    def __init__(self, path):
        self.path, self.items, self.blocks = path, [], []      # items: [name, Folder or file, block, count]


class File:
    def __init__(self, source, size, header, changed):
        self.source, self.size, self.header, self.changed = source, size, header, changed


def blocks_of(size):
    return -(-size // BLOCK)


def header_of(name, parent, size, changed):
    """The text before a file's contents; it holds its own length."""
    date = time.strftime('%d%b%Y', time.localtime(changed))
    kind = re.sub(r'[^A-Za-z0-9]', '', os.path.splitext(name)[1])[:15].lower() or 'bin'
    length, text = 0, b''
    for _ in range(3):
        text = ("@HEADER@\n@FILETYPE:binary@\n@FILEFORMAT:%s@\n@FILELEN:%d@\n@DATALEN:%d@\n@FILENAME:'%s'@\n"
                "@CREATEDDATE:'%s'@\n@LASTCHANGED:'%s'@\n@PARENTFOLDER:'%s'@\n@RUNNABLE:False@\n@HIDDEN:False@\n@DATA@\n"
                % (kind, length, size, name, date, date, parent)).encode()
        length = len(text) + size + 5
    return text


def read_folder(source, path, above, wrong):
    """The folder `source` as it will be at `path`. Links are followed, never in a circle."""
    folder, real = Folder(path or '/'), os.path.realpath(source)
    if real in above:
        wrong.append('%s: a link to a folder above it' % source)
        return folder
    for name in sorted(os.listdir(source)):
        at, place = os.path.join(source, name), path + '/' + name
        try:
            raw = name.encode()
        except UnicodeEncodeError:
            raw = b''
        if not 0 < len(raw) <= NAME_MAX or '\n' in name:
            wrong.append('%s: names have up to %d bytes' % (at, NAME_MAX))
        elif len(place.encode()) > 900:
            wrong.append('%s: the path is too long' % at)
        elif os.path.isdir(at):
            folder.items.append([name, read_folder(at, place, above | {real}, wrong), 0, 1])
        elif not os.path.isfile(at):
            wrong.append('%s: neither a file nor a folder' % at)
        else:
            info = os.stat(at)
            if info.st_size > DATA_MAX:
                wrong.append('%s: larger than 4 GB' % at)
            folder.items.append([name, File(at, info.st_size, header_of(name, path, info.st_size, info.st_mtime), info.st_mtime), 0, 0])
    if len(folder.items) > ENTRIES_MAX:
        wrong.append('%s: %d files; a folder holds %d' % (source, len(folder.items), ENTRIES_MAX))
    return folder


def folder_lines(folder):
    return [('ENTRY:%s,%s,BLOCK:%d,COUNT:%d,HIDDEN:0\n' % (name, 'DIR' if isinstance(what, Folder) else 'FILE', block, count)).encode()
            for name, what, block, count in folder.items]


def split_lines(folder, lines):
    """Which lines go into which block, as folder_write() does it."""
    room, parts, used = BLOCK - 64 - len(folder.path.encode()), [[]], 0
    for line in lines:
        if used + len(line) > room:
            parts.append([])
            used = 0
        parts[-1].append(line)
        used += len(line)
    return parts


def place_folders(folder, at, wrong):
    """Gives every folder its blocks, one after the other from `at`. The numbers in the
    lines are not known yet: room is left for the longest."""
    longest = [line + b'0' * 20 for line in folder_lines(folder)]
    count = len(split_lines(folder, longest))
    if count > PARTS_MAX:
        wrong.append('%s: too many files with long names in one folder' % folder.path)
    folder.blocks = list(range(at, at + count))
    at += count
    for item in folder.items:
        if isinstance(item[1], Folder):
            at = place_folders(item[1], at, wrong)
            item[2] = item[1].blocks[0]
    return at


def files_of(folder):
    for item in folder.items:
        if isinstance(item[1], Folder):
            yield from files_of(item[1])
        else:
            yield item


def write_folder(out, folder):
    parts = split_lines(folder, folder_lines(folder))
    parts += [[] for _ in range(len(folder.blocks) - len(parts))]
    for n, lines in enumerate(parts):
        text = b'FOLDER:%s\nENTRIES:%d\n' % (folder.path.encode(), len(lines))
        if n:
            text += b'PART:%d\n' % n
        if n + 1 < len(parts):
            text += b'NEXT:%d\n' % folder.blocks[n + 1]
        text += b''.join(lines) + b'@END\n'
        assert len(text) < BLOCK
        out.seek(folder.blocks[n] * BLOCK)
        out.write(text.ljust(BLOCK, b'\0'))
    for item in folder.items:
        if isinstance(item[1], Folder):
            write_folder(out, item[1])


def write_file(out, file, block):
    out.seek(block * BLOCK)
    out.write(file.header)
    left = file.size
    with open(file.source, 'rb') as f:
        while left:
            piece = f.read(min(PIECE, left))
            if not piece:
                sys.exit('%s became shorter while it was read' % file.source)
            out.write(piece)
            left -= len(piece)
    out.write(b'@END\n')


def storage_desc(total, used, label):
    size, date = total * BLOCK, time.strftime('%d%b%Y')
    text = '@MAGIC:%d@\n@DRIVE_NUMBER:1@\n' % 0x4D494E46
    text += "@DRIVE_NAME:'%s'@\n@PASSWORD:''@\n@PASSWORDPROTECTED:False@\n" % label
    for name, value in (('TOTAL', size), ('USED', used * BLOCK), ('FREE', size - used * BLOCK)):
        text += '@%s_SIZE_HI:%d@\n@%s_SIZE_LO:%d@\n' % (name, value >> 32, name, value & 0xFFFFFFFF)
    text += '@TOTAL_BLOCKS:%d@\n@USED_BLOCKS:%d@\n@FREE_BLOCKS:%d@\n@ROOT_BLOCK:1@\n' % (total, used, total - used)
    text += "@FILESYSTEM_LABEL:'%s'@\n@CREATEDDATE:'%s'@\n@LASTMOUNTED:'%s'@\n@END@\n" % (label, date, date)
    return text.encode().ljust(BLOCK, b'\0')


def size_of(text):
    m = re.fullmatch(r'(\d+)([KMGT]?)B?', text.upper())
    if not m:
        raise argparse.ArgumentTypeError('a size is a number with K, M, G or T')
    return int(m[1]) << {'': 0, 'K': 10, 'M': 20, 'G': 30, 'T': 40}[m[2]]


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('folder', nargs='?')
    p.add_argument('image')
    p.add_argument('--put', action='append', default=[], metavar='NAME=FOLDER')
    p.add_argument('--free', type=size_of, default=1 << 30)
    p.add_argument('--label', default='files')
    a = p.parse_args()
    if not a.folder and not a.put:
        p.error('which folder?')
    if not re.fullmatch(r"[A-Za-z0-9 _.-]{1,63}", a.label):
        p.error('a label has letters, digits, spaces, and . _ -')

    wrong = []
    for source in ([a.folder] if a.folder else []) + [x.partition('=')[2] for x in a.put]:
        if not os.path.isdir(source):
            sys.exit('%s is not a folder' % (source or '(nothing)'))
        if os.path.realpath(a.image).startswith(os.path.realpath(source) + os.sep):
            sys.exit('The image cannot be in the folder that goes into it.')
    root = read_folder(a.folder, '', frozenset(), wrong) if a.folder else Folder('/')
    for name, _, source in (x.partition('=') for x in a.put):
        if '/' in name or not 0 < len(name.encode()) <= NAME_MAX or any(i[0] == name for i in root.items):
            sys.exit('--put %s: not a free name' % name)
        root.items.append([name, read_folder(source, '/' + name, frozenset(), wrong), 0, 1])
    at = place_folders(root, 1, wrong)
    files = list(files_of(root))
    for item in files:
        item[2], item[3] = at, blocks_of(len(item[1].header) + item[1].size + 5)
        at += item[3]
    if wrong:
        sys.exit('These cannot go on a Minimal-OS drive:\n  ' + '\n  '.join(wrong[:40]) + ('\n  and %d more' % (len(wrong) - 40) if len(wrong) > 40 else ''))
    total = max(at + blocks_of(a.free), 16)
    if total > 0xFFFFFFFE:
        sys.exit('A drive holds up to 16 TB.')

    part, done, shown = a.image + '.part', 0, time.time()
    with open(part, 'wb') as out:
        for item in files:
            write_file(out, item[1], item[2])
            done += item[3]
            if time.time() - shown > 5:
                shown = time.time()
                print('%d%%' % (100 * done // at), flush=True)
        write_folder(out, root)
        out.seek(0)
        out.write(storage_desc(total, at, a.label))
        out.truncate(total * BLOCK)
    os.replace(part, a.image)
    print('%s: %d files, %.1f MB, %.1f MB free' % (a.image, len(files), at * BLOCK / 1e6, (total - at) * BLOCK / 1e6))


if __name__ == '__main__':
    main()
