#!/usr/bin/env python3
"""Build and independently check portable Windows render crash evidence."""
import argparse
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path, PureWindowsPath
import re
import stat
import struct
import sys
import time

# Per invocation: 512 loaded-image handles, 32 retained images/symbol candidates,
# 512 MiB total image bytes, 64 MiB dump, 1 MiB copy blocks. No full-memory dump.
MAX_MODULES = 512
MAX_FILES = 32
MAX_IMAGE_BYTES = 512 * 1024 * 1024
MAX_DUMP_BYTES = 64 * 1024 * 1024
BLOCK_BYTES = 1024 * 1024
RELEVANT_DLLS = {'opengl32.dll', 'libgallium_wgl.dll', 'libglapi.dll', 'libegl.dll',
                 'libglesv2.dll', 'vulkan-1.dll'}


def _metadata(value):
    return (value.st_dev, value.st_ino, value.st_size, value.st_mtime_ns)


@contextmanager
def open_symbol(path):
    before = path.lstat()
    if (not stat.S_ISREG(before.st_mode) or before.st_nlink != 1
            or getattr(before, 'st_file_attributes', 0) & 0x400):
        raise OSError('symbol candidate must be a regular file with one link')
    flags = (os.O_RDONLY | getattr(os, 'O_NONBLOCK', 0)
             | getattr(os, 'O_BINARY', 0) | getattr(os, 'O_NOFOLLOW', 0))
    descriptor = os.open(path, flags)
    try:
        opened = os.fstat(descriptor)
        after = path.lstat()
        if (not stat.S_ISREG(opened.st_mode) or opened.st_nlink != 1
                or (opened.st_dev, opened.st_ino) != (before.st_dev, before.st_ino)
                or _metadata(before) != _metadata(after)):
            raise OSError('symbol candidate changed during open')
        stream = os.fdopen(descriptor, 'rb')
    except BaseException:
        os.close(descriptor)
        raise
    with stream:
        yield stream


def validate_dump(path, exception_code, thread_id):
    """Reject empty/partial dumps; require exception, module and thread streams."""
    with open_symbol(path) as source:
        validate_dump_stream(source, exception_code, thread_id)


def validate_dump_stream(source, exception_code, thread_id):
    # Read through the collector's owning handle, never a reopened output path.
    source.seek(0)
    size = os.fstat(source.fileno()).st_size
    header = source.read(32)
    if not 32 <= size <= MAX_DUMP_BYTES or len(header) != 32:
        raise OSError('missing, partial or oversized minidump')
    signature, version, streams, directory = struct.unpack_from('<4I', header)
    if signature != 0x504d444d or version & 0xffff != 0xa793:
        raise OSError('invalid minidump header')
    if not 3 <= streams <= 512 or directory > size - streams * 12:
        raise OSError('invalid minidump stream directory')
    source.seek(directory)
    entries = {}
    for _index in range(streams):
        entry = source.read(12)
        if len(entry) != 12:
            raise OSError('partial minidump directory')
        kind, length, offset = struct.unpack('<3I', entry)
        if kind == 0 and length == 0:
            continue  # DbgHelp may pad the directory with UnusedStream entries.
        if length == 0 or length > size or offset > size - length:
            raise OSError('partial minidump stream')
        if kind in entries:
            raise OSError('duplicate minidump stream')
        entries[kind] = (length, offset)
    if not {3, 4, 6}.issubset(entries):
        raise OSError('minidump lacks threads, modules or exception')
    exception_length, exception_offset = entries[6]
    if exception_length < 168:
        raise OSError('partial minidump exception')
    source.seek(exception_offset)
    exception = source.read(168)
    if len(exception) != 168:
        raise OSError('partial minidump exception')
    if (struct.unpack_from('<I', exception)[0] != thread_id
            or struct.unpack_from('<I', exception, 8)[0] != exception_code):
        raise OSError('minidump exception does not match this invocation')
    context_size, context_offset = struct.unpack_from('<2I', exception, 160)
    if context_size < 1232 or context_size > size or context_offset > size - context_size:
        raise OSError('minidump exception lacks AMD64 registers')
    context = _read(source, context_offset, 256)
    registers = dict(zip(AMD64_REGISTERS, struct.unpack_from('<17Q', context, 120)))
    registers['eflags'] = struct.unpack_from('<I', context, 68)[0]
    address, count = struct.unpack_from('<QI', exception, 24)
    flags = struct.unpack_from('<I', context, 48)[0]
    if flags & 0x100003 != 0x100003 or not registers['rsp'] or count > 15:
        raise OSError('invalid AMD64 exception context')
    information = list(struct.unpack_from(f'<{count}Q', exception, 40))
    result = dict(exception_code=exception_code, thread_id=thread_id, exception_address=address,
                  exception_information=information, registers=registers)
    if exception_code in (0xc0000005, 0xc0000006):
        access = {0: 'read', 1: 'write', 8: 'execute'}
        if count < 2 or information[0] not in access or address != registers['rip']:
            raise OSError('invalid minidump access violation')
        result.update(access_type=access[information[0]], accessed_address=information[1])

    def records(kind, width):
        length, offset = entries[kind]
        if length < 4:
            raise OSError('partial minidump list')
        count = _uint(source, offset)
        if not 1 <= count <= MAX_MODULES or length < 4 + count * width:
            raise OSError('invalid minidump list size')
        for index in range(count):
            yield _read(source, offset + 4 + index * width, width)

    threads = {}
    for thread in records(3, 48):
        tid = struct.unpack_from('<I', thread)[0]
        start, stack, stack_rva, length, rva = struct.unpack_from('<Q4I', thread, 24)
        if (not tid or tid in threads or not stack or stack_rva < 32 or stack_rva > size - stack
                or length < 1232 or rva < 32 or rva > size - length):
            raise OSError('invalid minidump thread stack or context')
        # The stack RVA locates the bytes in the dump. StartOfMemoryRange
        # locates them in the debuggee. Require a saved word at RSP in both
        # the thread context and the separately supplied exception context.
        thread_flags, rsp = struct.unpack('<I100xQ', _read(source, rva + 48, 112))
        end = start + stack
        if (thread_flags & 0x100003 != 0x100003 or not start or end > 1 << 64
                or not start <= rsp <= end - 8
                or (tid == thread_id and not start <= registers['rsp'] <= end - 8)):
            raise OSError('minidump thread stack does not cover the saved AMD64 context')
        threads[tid] = dict(id=tid, stack_bytes=stack)
    if thread_id not in threads:
        raise OSError('minidump lacks faulting thread stack')
    modules = {}
    for module in records(4, 108):
        base, image_size, checksum, stamp, name_rva = struct.unpack_from('<Q4I', module)
        if not base or not image_size or base in modules or name_rva < 32:
            raise OSError('invalid minidump module identity')
        length = _uint(source, name_rva)
        if not 0 < length <= 65534 or length % 2:
            raise OSError('invalid minidump module name length')
        try:
            name = PureWindowsPath(_read(source, name_rva + 4, length).decode('utf-16-le')).name
        except UnicodeError as error:
            raise OSError('invalid minidump module name') from error
        _check_name(name)
        item = dict(name=name, base=base, image_size=image_size, checksum=checksum, timestamp=stamp)
        signature, _, high, low = struct.unpack_from('<4I', module, 24)
        if signature == 0xfeef04bd:
            item['version'] = f'{high >> 16}.{high & 65535}.{low >> 16}.{low & 65535}'
        cv_size, cv_rva = struct.unpack_from('<2I', module, 76)
        if cv_size >= 24:
            if cv_rva > size - cv_size:
                raise OSError('partial module CodeView record')
            tag, guid, age = struct.unpack('<4s16sI', _read(source, cv_rva, 24))
            if tag == b'RSDS':
                item.update(pdb_guid=guid.hex(), pdb_age=age)
        modules[base] = item
    result.update(threads=list(threads.values()), modules=sorted(modules.values(), key=lambda m: m['base']))
    result['dump'] = _digest(source, MAX_DUMP_BYTES)
    return result


AMD64_REGISTERS = ('rax', 'rcx', 'rdx', 'rbx', 'rsp', 'rbp', 'rsi', 'rdi',
                   'r8', 'r9', 'r10', 'r11', 'r12', 'r13', 'r14', 'r15', 'rip')
SCHEMA = 'luminumbra.render_crash.v1'


def _read(source, offset, length):
    source.seek(offset)
    data = source.read(length)
    if len(data) != length:
        raise OSError('truncated diagnostic file')
    return data


def _uint(source, offset):
    return struct.unpack('<I', _read(source, offset, 4))[0]


def _check_name(name):
    if (not isinstance(name, str) or not name or name in ('.', '..')
            or any(c in name for c in '/\\:\0')):
        raise OSError('expected a path-free file name')


def _digest(source, budget, deadline=None):
    length = os.fstat(source.fileno()).st_size
    if not 0 < length <= budget:
        raise OSError('invalid diagnostic file size')
    digest = hashlib.sha256()
    source.seek(0)
    remaining = length
    while remaining:
        if deadline is not None and time.monotonic() >= deadline:
            raise OSError('module identity deadline reached')
        block = source.read(min(BLOCK_BYTES, remaining))
        if not block:
            raise OSError('truncated diagnostic file')
        digest.update(block)
        remaining -= len(block)
    if source.read(1):
        raise OSError('diagnostic file changed during hashing')
    return dict(bytes=length, sha256=digest.hexdigest())


def _pdb_identity(source):
    # MSF 7.0 stream 1 begins with version, signature, age and GUID. Resolve
    # only its first block, including when the stream directory spans blocks.
    if _read(source, 0, 32) != b'Microsoft C/C++ MSF 7.00\r\n\x1aDS\0\0\0':
        raise OSError('missing MSF 7 PDB header')
    block, _, blocks, length, _, table = struct.unpack('<6I', _read(source, 32, 24))
    if (block not in (512, 1024, 2048, 4096, 8192, 16384, 32768)
            or blocks * block != os.fstat(source.fileno()).st_size
            or not 16 <= length <= block * (block // 4)):
        raise OSError('invalid PDB superblock')

    def entry(offset):
        if offset > length - 4:
            raise OSError('invalid PDB stream directory')
        page = _uint(source, table * block + 4 * (offset // block))
        return _uint(source, page * block + offset % block)

    count, first, info = entry(0), entry(4), entry(8)
    if count < 2 or not 28 <= info <= blocks * block:
        raise OSError('missing PDB info stream')
    skipped = 0 if first == 0xffffffff else (first + block - 1) // block
    start = entry(4 * (1 + count + skipped)) * block
    age, guid = struct.unpack('<I16s', _read(source, start + 8, 20))
    return guid.hex(), age


def _check_image(source, module, require_dwarf):
    if _read(source, 0, 2) != b'MZ':
        raise OSError('missing PE header')
    pe = _uint(source, 60)
    signature, machine, count, timestamp, symbols, entries, optional = struct.unpack(
        '<4sHHIIIH', _read(source, pe, 22))
    if (signature != b'PE\0\0' or machine != 0x8664 or not 1 <= count <= 96
            or optional < 68 or _read(source, pe + 24, 2) != b'\x0b\x02'):
        raise OSError('invalid AMD64 PE header')
    if (timestamp != module['timestamp'] or _uint(source, pe + 24 + 56) != module['image_size']
            or (module['checksum'] and _uint(source, pe + 24 + 64) != module['checksum'])):
        raise OSError(f"{module['name']} PE identity does not match minidump")
    if not require_dwarf:
        return
    # MinGW emits long section names as offsets into the COFF string table.
    strings = symbols + 18 * entries
    length = os.fstat(source.fileno()).st_size
    if not symbols or strings > length - 4:
        raise OSError('missing matching PDB or embedded DWARF')
    string_bytes = _uint(source, strings)
    names = set()
    for index in range(count):
        section = _read(source, pe + 24 + optional + index * 40, 40)
        name = section[:8].rstrip(b'\0')
        size, raw = struct.unpack_from('<II', section, 16)
        if (name.startswith(b'/') and name[1:].isdigit() and size and 0 < raw <= length - size
                and 4 <= int(name[1:]) < string_bytes <= length - strings):
            source.seek(strings + int(name[1:]))
            names.add(source.read(min(32, string_bytes - int(name[1:]))).partition(b'\0')[0])
    if not {b'.debug_info', b'.debug_line'} <= names:
        raise OSError('missing matching PDB or embedded DWARF')


def _file_path(directory, entry):
    _check_name(entry['name'])
    group = entry['group']
    if type(group) is not int or not 0 <= group < MAX_MODULES:
        raise OSError('invalid image group')
    parent = directory / f'image-{group:03d}'
    if parent.resolve(strict=True) != directory.resolve(strict=True) / parent.name:
        raise OSError('redirected image directory')
    return parent / entry['name']


def _manifest(directory, dump, executable_base, files, module_hashes):
    modules = {item['base']: item.copy() for item in dump['modules']}
    if executable_base not in modules or not 1 <= len(files) <= MAX_FILES:
        raise OSError('missing executable or invalid file count')
    executable = modules[executable_base]
    images = {}
    pdb = None
    for entry in files:
        module = modules.get(entry['base'])
        if not module:
            raise OSError('retained image missing from minidump')
        if entry['role'] == 'symbol_candidate':
            if module is executable and entry['name'].lower().endswith('.pdb'):
                pdb = entry
            continue
        role = 'executable' if module is executable else 'module'
        if (entry['role'] != role or entry['base'] in images
                or entry['name'].casefold() != module['name'].casefold()):
            raise OSError('retained image does not match minidump')
        module['sha256'] = entry['sha256']
        images[entry['base']] = entry
    for base, module in modules.items():
        if (base == executable_base or module['name'].lower() in RELEVANT_DLLS) and base not in images:
            raise OSError('missing executable or loaded graphics image')
        if base in images:
            with open_symbol(_file_path(directory, images[base])) as source:
                _check_image(source, module, require_dwarf=base == executable_base and not pdb)
        elif 'version' not in module:
            # Unretained DLLs have their PE identity in the dump. For images
            # without a file version the debugger also hashes the loader handle.
            digest = module_hashes.get(base)
            if not isinstance(digest, str) or not re.fullmatch('[0-9a-f]{64}', digest):
                raise OSError('missing hash for unversioned module')
            module['sha256'] = digest
    image = images[executable_base]
    if pdb:
        with open_symbol(_file_path(directory, pdb)) as source:
            guid, age = _pdb_identity(source)
        if (guid, age) != (executable.get('pdb_guid'), executable.get('pdb_age')):
            raise OSError('PDB GUID/age does not match loaded executable')
        symbols = dict(format='pdb', name=pdb['name'], sha256=pdb['sha256'])
    else:
        symbols = dict(format='embedded_dwarf', name=image['name'], sha256=image['sha256'])
    return dict(dump, schema=SCHEMA, executable_base=executable_base, modules=list(modules.values()),
                files=files, symbols=symbols)


def write_manifest(directory, data, dump, images, budget, deadline):
    # Compare independent Win32 observations before publishing the portable record.
    for key in ('thread_id', 'exception_code', 'exception_address', 'exception_information',
                'access_type', 'accessed_address', 'registers'):
        if data.get(key) != dump.get(key):
            raise OSError(f'minidump {key} differs from debug event')
    files = []
    for item in data['files']:
        entry = {key: item[key] for key in ('name', 'role', 'group', 'bytes', 'sha256')}
        entry['base'] = data['modules'][entry['group']]['base']
        files.append(entry)
    retained = {item['base'] for item in files if item['role'] != 'symbol_candidate'}
    hashes = {}
    for module in dump['modules']:
        base = module['base']
        if base in retained or 'version' in module:
            continue
        if base not in images or images[base][0].name.casefold() != module['name'].casefold():
            raise OSError('unversioned module missing from debug events')
        identity = _digest(images[base][1], budget, deadline)
        hashes[base] = identity['sha256']
        budget -= identity['bytes']
    record = _manifest(directory, dump, data['executable_base'], files, hashes)
    with (directory / 'manifest.json').open('x', encoding='utf-8') as output:
        json.dump(record, output, indent=2)
        output.write('\n')
    data['modules'] = record['modules']
    data['symbols'] = record['symbols']
    data['dump'] = record['dump']


def _read_json(path):
    with open_symbol(path) as source:
        payload = source.read(BLOCK_BYTES + 1)
    if len(payload) > BLOCK_BYTES:
        raise OSError('oversized crash evidence record')
    record = json.loads(payload)
    if not isinstance(record, dict):
        raise OSError('invalid crash evidence record')
    return record


def validate_bundle(directory):
    """Verify a downloaded bundle using only its own files, never the build tree."""
    try:
        record = _read_json(directory / 'manifest.json')
        if not record.get('modules'):
            raise OSError('missing crash module list')
        with open_symbol(directory / 'exception.dmp') as source:
            dump = validate_dump_stream(source, record['exception_code'], record['thread_id'])
        files = record['files']
        if not isinstance(files, list) or not 1 <= len(files) <= MAX_FILES:
            raise OSError('invalid crash file list')
        budget = MAX_IMAGE_BYTES
        for entry in files:
            with open_symbol(_file_path(directory, entry)) as source:
                digest = _digest(source, budget)
            if digest['sha256'] != entry['sha256'] or digest['bytes'] != entry['bytes']:
                raise OSError('retained file size or SHA-256 mismatch')
            budget -= digest['bytes']
        hashes = {item['base']: item['sha256'] for item in record['modules'] if 'sha256' in item}
        if record != _manifest(directory, dump, record['executable_base'], files, hashes):
            raise OSError('crash manifest does not match retained files and dump')
        return record
    except (KeyError, TypeError, ValueError, RecursionError) as error:
        raise OSError('invalid crash manifest') from error


def check_artifacts(root):
    # Each shard may have no crashes. A reported fault must identify this
    # invocation's own bundle, even if another case produced a valid one.
    paths = list((root / 'render-runner').glob('*.process.json'))
    paths.extend((root / 'render-debugger').glob('debugger-smoke-*/process.json'))
    bundles = set((root / 'render-runner').glob('native-failure-*'))
    bundles.update((root / 'render-debugger').glob('debugger-smoke-*/native-failure-*'))
    crashes = []
    for path in sorted(paths):
        receipt = _read_json(path)
        data = receipt.get('native_diagnostics', {})
        if 'exception_code' not in data and receipt.get('return_code') not in (0xc0000005, -1073741819):
            continue
        if (data.get('status') != 'retained' or data.get('dump_status') != 'retained'
                or receipt.get('binary_identity_status') != 'verified'):
            raise OSError(f'{path.name}: incomplete Windows crash evidence')
        directory = path.parent / PureWindowsPath(data['directory']).name
        if directory not in bundles or directory.resolve() != path.parent.resolve() / directory.name:
            raise OSError('invalid crash evidence directory')
        bundles.remove(directory)
        record = validate_bundle(directory)
        image = next(item for item in record['files'] if item['role'] == 'executable')
        if (image['sha256'] != receipt.get('binary_sha256')
                or any(record.get(key) != data.get(key) for key in
                       ('modules', 'thread_id', 'exception_code', 'registers', 'exception_information',
                        'exception_address', 'access_type', 'accessed_address',
                        'executable_base', 'dump', 'symbols'))):
            raise OSError(f'{path.name}: crash bundle does not match process receipt')
        # Index the instruction's module, not the possibly unmapped data
        # address. A null call or JIT fault might not belong to any image.
        address = record['exception_address']
        fault = next((dict(name=m['name'], rva=address - m['base'])
                      for m in record['modules'] if m['base'] <= address < m['base'] + m['image_size']), None)
        origin = 'debugger-smoke' if path.name == 'process.json' else 'render-runner'
        crashes.append(dict(origin=origin, case=path.name, bundle=directory.name, executable=image['name'],
                            sha256=image['sha256'], code=record['exception_code'], fault=fault))
        print(f"{path.name}: {record['exception_code']:#010x}, {len(record['modules'])} modules, "
              f"{len(record['threads'])} threads, {record['symbols']['format']}")
    for directory in bundles:
        # Timeouts and ordinary nonzero exits can leave image-only directories.
        if (directory / 'manifest.json').exists() or (directory / 'exception.dmp').exists():
            raise OSError('crash bundle lacks a matching process receipt')
    if crashes:
        with (root / 'render-crashes.json').open('x', encoding='utf-8') as index:
            json.dump(crashes, index, indent=2)
            index.write('\n')
    print(f'Verified {len(crashes)} Windows render crash bundles')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    inputs = parser.add_mutually_exclusive_group(required=True)
    inputs.add_argument('--artifacts', type=Path)
    inputs.add_argument('--bundle', type=Path)
    args = parser.parse_args()
    try:
        if args.bundle:
            validate_bundle(args.bundle)
        else:
            check_artifacts(args.artifacts)
    except (OSError, ValueError, TypeError, KeyError) as error:
        sys.exit(f'Windows crash evidence validation failed: {error}')
