"""Aplica os áudios do instalador v4 e guarda os bytes originais para restauração."""

import argparse
import hashlib
import json
import os
from collections import defaultdict
from contextlib import ExitStack, contextmanager
from dataclasses import dataclass
from pathlib import Path, PureWindowsPath
import shutil
import struct
import sys
import tempfile
import zipfile


TOOLS = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(TOOLS), str(TOOLS / 'nu2_shader_extractor')]
from game_regions import default_addcont, find_patch, read_sfo, title_id
from nu2toc import read_new, read_old


INSTALLER = 'Dublagem PT-BR LEGO Dimensions.exe'
INSTALLER_SHA256 = 'f5f89b64fafb17615c8437460806caa27fee77e44252fb1756a8188b814182a3'
STORE = Path(os.environ.get('LOCALAPPDATA', Path.home())) / 'Dublagem PT-BR LEGO Dimensions' / 'launcher'
BACKUP_DIR = Path('backup/dublagem_ptbr')
STATE_NAME = 'dublagem_ptbr.state'
BACKUP_NAME = 'backup_original.bin'
LEGACY_STATE = Path('assets') / STATE_NAME


@dataclass
class Edit:
    offset: int
    before: bytes
    after: bytes | memoryview


def sha1(data):
    return hashlib.sha1(data).hexdigest()


def read_at(file, offset, length):
    file.seek(offset)
    data = file.read(length)
    if len(data) != length:
        raise ValueError(f'Arquivo incompleto: {file.name}, posição {offset}.')
    return data


def file_identity(file):
    stat = os.fstat(file.fileno())
    return [stat.st_dev, stat.st_ino, stat.st_size]


def sync(file):
    file.flush()
    os.fsync(file.fileno())


@contextmanager
def atomic_file(path):
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as temp:
        temp_path = Path(temp.name)
        try:
            yield temp
            sync(temp)
            temp.close()
            os.replace(temp_path, path)
        finally:
            temp.close()
            temp_path.unlink(missing_ok=True)


@contextmanager
def exclusive(path):
    # Impede que o jogo ou outro instalador leia um pacote durante a alteração.
    if os.name != 'nt':
        with path.open('r+b') as file:
            yield file
        return
    import ctypes
    from ctypes import wintypes
    import msvcrt

    kernel = ctypes.WinDLL('kernel32', use_last_error=True)
    create = kernel.CreateFileW
    create.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
                       wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
    create.restype = wintypes.HANDLE
    handle = create(str(path), 0xc0000000, 0, None, 3, 0x80, None)
    if handle == wintypes.HANDLE(-1).value:
        raise OSError(ctypes.get_last_error(), 'Não foi possível abrir para alteração', str(path))
    try:
        fd = msvcrt.open_osfhandle(handle, os.O_RDWR | os.O_BINARY)
    except OSError:
        kernel.CloseHandle.argtypes = [wintypes.HANDLE]
        kernel.CloseHandle(handle)
        raise
    with os.fdopen(fd, 'r+b') as file:
        yield file


def read_installer(source, cache):
    with source.open('rb') as file:
        if hashlib.file_digest(file, 'sha256').hexdigest() != INSTALLER_SHA256:
            raise ValueError('Selecione o instalador original da dublagem PT-BR v4.')
        with zipfile.ZipFile(file) as archive:
            index = json.loads(archive.read('dados/indice.json').decode('utf-8-sig'))
            voices = archive.read('dados/dublagem.bin')
        if cache and source.resolve() != cache.resolve():
            file.seek(0)
            with atomic_file(cache) as out:
                shutil.copyfileobj(file, out, 1024 * 1024)
    return index, memoryview(voices)


def package_paths(app, patch, dlc, group):
    if group['grupo'] == 'dlc':
        if dlc:
            for header in sorted(dlc.glob('**/' + group['hdr'])):
                dats = [header.parent / name for name in group['dats']]
                if all(path.is_file() for path in dats):
                    yield header, dats
        return

    def effective(name):
        relative = Path(*PureWindowsPath(name).parts)
        if patch and (patch / relative).is_file():
            return patch / relative
        path = app / relative
        return path if path.is_file() else None

    header = effective(group['hdr'])
    dats = list(dict.fromkeys(path for name in group['dats'] if (path := effective(name))))
    if header and dats:
        yield header, dats


def audio_rows(header, file):
    fields = []
    if header[4:8] == b'.CC4':
        rows = read_new(header, size_fields=fields)
        endian, prefix = '>', 0
    else:
        rows = read_old(header[4:], size_fields=fields)
        endian, prefix = '<', 4
    by_name = defaultdict(list)
    for row, field in zip(rows, fields):
        name, size, stored, offset, packed = row
        if name.lower().endswith('.ogg'):
            by_name[PureWindowsPath(name).name.casefold()].append((size, stored, offset, packed, field + prefix))
    if not by_name:
        raise ValueError(f'Índice de áudio não reconhecido em {file}.')
    return by_name, endian


def plan_dub(index, voices, app, patch, dlc, opened):
    entries = defaultdict(list)
    for entry in index['entradas']:
        entries[entry['hdr']].append(entry)
    edits = defaultdict(list)
    completed, conflicts, absent = 0, 0, 0
    for number, (name, group) in enumerate(index['grupos'].items()):
        print(f'PROGRESSO {10 + 50 * number // len(entries)} {name}')
        found = set()
        packages = list(package_paths(app, patch, dlc, group))
        if not packages:
            absent += len(entries[name])
            continue
        for header, dats in packages:
            hdr = opened(header).read()
            rows, endian = audio_rows(hdr, header)
            files = [opened(path) for path in dats]
            sizes = [file_identity(file)[-1] for file in files]
            for i, entry in enumerate(entries[name]):
                length = entry['n']
                voice = voices[entry['blob']:entry['blob'] + length]
                expected = entry['eng_len']
                original_sha = entry['eng_sha']
                matches = []
                for size, stored, offset, packed, field in rows.get(entry['nome'].casefold(), ()):
                    if size != stored or packed or any(offset + stored > capacity for capacity in sizes):
                        continue
                    if stored == length and sha1(read_at(files[0], offset, length)) == entry['sha']:
                        raise ValueError('Dublagem já aplicada fora do launcher. Restaure o áudio pelo instalador original primeiro.')
                    if stored != expected or length > stored:
                        continue
                    originals = [read_at(file, offset, stored) for file in files]
                    if all(original.startswith(b'OggS') and (not original_sha or sha1(original) == original_sha)
                           for original in originals):
                        matches.append((offset, field, originals))
                if len(matches) != 1:
                    continue
                if len(voice) != length or sha1(voice) != entry['sha'] or voice[:4] != b'OggS':
                    raise ValueError(f'Áudio danificado: {entry["nome"]}.')
                offset, field, originals = matches[0]
                edits[header].append(Edit(field, hdr[field:field + 8], struct.pack(endian + 'II', length, length)))
                for dat, original in zip(dats, originals):
                    edits[dat].append(Edit(offset, original[:length], voice))
                found.add(i)
        completed += len(found)
        conflicts += len(entries[name]) - len(found)
    for path, changes in edits.items():
        changes.sort(key=lambda edit: edit.offset)
        for previous, current in zip(changes, changes[1:]):
            if previous.offset + len(previous.before) > current.offset:
                raise ValueError(f'Entradas de áudio sobrepostas: {path}.')
    return edits, completed, conflicts, absent


def read_state(path):
    with path.open('rb') as file:
        status = file.readline().strip().decode('ascii')
        if status not in ('active', 'pending', 'inactive'):
            raise ValueError(f'Estado da dublagem inválido: {path}.')
        return status, json.load(file)


def write_state(path, status, records):
    with atomic_file(path) as file:
        file.write((status + '\n').encode('ascii'))
        file.write(json.dumps(records, ensure_ascii=False).encode('utf-8'))


def package_signature(file, size, ranges):
    # Amostra apenas bytes que a dublagem não altera. A assinatura sobrevive
    # à cópia para outro disco, onde o volume e o identificador do arquivo mudam.
    digest = hashlib.sha256()
    width = 64 * 1024
    for start in sorted({max(0, size * i // 4 - width // 2) for i in range(5)}):
        cursor, end = start, min(start + width, size)
        for offset, length, *_ in ranges:
            if offset >= end:
                break
            if offset + length <= cursor:
                continue
            if offset > cursor:
                digest.update(read_at(file, cursor, offset - cursor))
            cursor = offset + length
        if cursor < end:
            digest.update(read_at(file, cursor, end - cursor))
    return digest.hexdigest()


def backup_edits(backup, edits, opened, roots):
    records = []
    # Uma pasta de DLCs ou de atualização pode estar dentro da própria pasta do jogo.
    locations = sorted(((kind, root) for kind, root in roots.items() if root), key=lambda pair: -len(pair[1].parts))
    with atomic_file(backup) as file:
        for path, changes in edits.items():
            kind, root = next((pair for pair in locations if path.is_relative_to(pair[1])), (None, None))
            if root is None:
                raise ValueError(f'Pacote fora das pastas configuradas: {path}.')
            ranges = []
            for edit in changes:
                ranges.append([edit.offset, len(edit.before), file.tell(), sha1(edit.before), sha1(edit.after)])
                file.write(edit.before)
            target = opened(path)
            size = os.fstat(target.fileno()).st_size
            records.append({
                'root': kind, 'path': path.relative_to(root).as_posix(), 'size': size,
                'signature': package_signature(target, size, ranges), 'ranges': ranges,
            })
    return records


def restore(state, backup, status, journal, opened, roots, legacy=False):
    targets = []
    if legacy:
        for path, (identity, ranges) in journal['files'].items():
            file = opened(Path(path))
            if file_identity(file) != identity:
                raise ValueError(f'Arquivo foi substituído depois da instalação: {path}.')
            targets.append((Path(path), file, ranges))
    else:
        for record in journal['files']:
            root = roots.get(record['root'])
            if not root:
                raise ValueError('Selecione as pastas originais do jogo, da atualização e das DLCs no launcher.')
            relative = Path(record['path'])
            path = (root / relative).resolve()
            if relative.anchor or '..' in relative.parts or not path.is_relative_to(root):
                raise ValueError(f'Caminho de pacote inválido na cópia de segurança: {relative}.')
            file = opened(path)
            ranges = record['ranges']
            size = os.fstat(file.fileno()).st_size
            if size != record['size'] or package_signature(file, size, ranges) != record['signature']:
                raise ValueError(f'Pacote diferente do registrado na cópia de segurança: {path}.')
            targets.append((path, file, ranges))

    with backup.open('rb') as original:
        # Confere a cópia de segurança e todos os destinos antes de restaurar o primeiro trecho.
        for path, file, ranges in targets:
            for offset, length, position, before, after in ranges:
                saved = read_at(original, position, length)
                current = read_at(file, offset, length)
                if sha1(saved) != before or (status == 'active' and sha1(current) not in (before, after)):
                    raise ValueError(f'Áudio ou cópia de segurança alterados: {path}, posição {offset}.')
        write_state(state, 'pending', journal)
        for _, file, ranges in targets:
            for offset, length, position, _, _ in ranges:
                file.seek(offset)
                file.write(read_at(original, position, length))
            sync(file)
    if legacy:
        state.unlink()
    else:
        write_state(state, 'inactive', journal)


def run(args, stack, app, backup_dir):
    files = {}

    def opened(path):
        path = path.resolve()
        if path not in files:
            context = path.open('rb') if args.check else exclusive(path)
            files[path] = stack.enter_context(context)
        return files[path]

    state = backup_dir / STATE_NAME if backup_dir else None
    status, journal = read_state(state) if state and state.is_file() else ('inactive', None)
    if args.disable and status == 'inactive' and LEGACY_STATE.is_file():
        status, journal = read_state(LEGACY_STATE)
        key = journal['backup']
        if len(key) != 64 or any(c not in '0123456789abcdef' for c in key):
            raise ValueError(f'Caminho da cópia de segurança inválido: {LEGACY_STATE}.')
        print('PROGRESSO 10 Restaurando os arquivos originais...')
        restore(LEGACY_STATE, STORE / key / BACKUP_NAME, status, journal, opened, {}, legacy=True)
        print('Áudio original restaurado.')
        return
    if not app:
        raise ValueError('Selecione uma instalação CUSA01176 ou CUSA00935 nas configurações do launcher.')
    patch_name = args.patch or find_patch(app)
    patch = Path(patch_name).resolve() if patch_name else None
    region = title_id(app)
    dlc_name = args.addcont or default_addcont(app)
    dlc = Path(dlc_name).resolve() if dlc_name else None
    roots = {'game': app, 'patch': patch, 'dlc': dlc}
    backup = backup_dir / BACKUP_NAME
    if args.disable:
        if status == 'inactive':
            return
        if journal['region'] != region or (patch and title_id(patch) != region):
            raise ValueError('Selecione o jogo e a atualização da região registrada na cópia de segurança.')
        print('PROGRESSO 10 Restaurando os arquivos originais...')
        restore(state, backup, status, journal, opened, roots)
        print('Áudio original restaurado.')
        return
    if status != 'inactive' or LEGACY_STATE.exists():
        raise ValueError('Desative ou restaure a dublagem antes de instalar de novo.')
    version = read_sfo((patch or app) / 'sce_sys' / 'param.sfo').get('APP_VER')
    supported = version == '01.24' or (region == 'CUSA00935' and version == '01.23')
    if not supported or (patch and title_id(patch) != region):
        raise ValueError('A dublagem requer a atualização da mesma região: CUSA01176 (01.24) ou CUSA00935 (01.23/01.24).')
    cache = STORE / INSTALLER
    print('PROGRESSO 5 Conferindo o pacote da dublagem PT-BR...')
    index, voices = read_installer(Path(args.installer) if args.installer else cache, None if args.check else cache)
    edits, completed, conflicts, absent = plan_dub(index, voices, app, patch, dlc, opened)
    print(f'Áudios compatíveis: {completed}. Divergentes: {conflicts}. Pacotes ausentes: {absent} áudios.')
    if not completed:
        raise ValueError('Nenhum áudio original compatível foi localizado.')
    if args.check:
        return
    print('PROGRESSO 65 Guardando os arquivos originais...')
    journal = {'region': region, 'files': backup_edits(backup, edits, opened, roots)}
    write_state(state, 'pending', journal)
    try:
        print('PROGRESSO 85 Aplicando os áudios dublados...')
        for path, changes in edits.items():
            file = opened(path)
            for edit in changes:
                file.seek(edit.offset)
                file.write(edit.after)
            sync(file)
        write_state(state, 'active', journal)
    except BaseException:
        restore(state, backup, 'pending', journal, opened, roots)
        raise
    print(f'Dublagem PT-BR ativada. Cópia de segurança: {backup.parent}')


def main():
    sys.stdout.reconfigure(encoding='utf-8')
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--enable', action='store_true')
    mode.add_argument('--disable', action='store_true')
    mode.add_argument('--check', action='store_true')
    parser.add_argument('--app0')
    parser.add_argument('--patch')
    parser.add_argument('--addcont')
    parser.add_argument('--installer')
    args = parser.parse_args()

    try:
        with ExitStack() as stack:
            app = Path(args.app0).resolve() if args.app0 else None
            if app and not title_id(app):
                app = None
            backup_dir = app / BACKUP_DIR if app else None
            if not args.check:
                locks = [backup_dir / 'launcher.lock'] if backup_dir else []
                if LEGACY_STATE.is_file():
                    locks.append(STORE / 'launcher.lock')
                for lock in locks:
                    lock.parent.mkdir(parents=True, exist_ok=True)
                    lock.touch(exist_ok=True)
                    stack.enter_context(exclusive(lock))
            run(args, stack, app, backup_dir)
    except (OSError, ValueError, KeyError, struct.error, zipfile.BadZipFile) as error:
        print(f'ERRO {error}')
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
