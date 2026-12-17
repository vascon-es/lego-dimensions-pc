"""Vozes em espanhol (castelhano) e italiano para o port.

O LEGO Dimensions do PS4 so tem vozes em ingles, frances, alemao, dinamarques e espanhol latino (MEX); as configuracoes
de audio do jogo base e dos pacotes de nivel do ano 1 ja dizem Localise "Spa" / "Ita", mas os arquivos nunca vieram e o
\\audio\\localisation.txt do PS4 deixa Spanish / Italian comentados (o jogo cai no ingles). No PS3 essas vozes vinham num
DLC gratuito, o DLC15 (EU_DLC15, OPUS_LanguagePack), com as falas em .CBX (Chatterbox da TT) e as cenas em .MSF.

Este script monta, a partir desse DLC do PS3, um mod de arquivos soltos que o mods.py ja sabe carregar (os arquivos
novos entram na tabela do PATCH):
  - cada fala .CBX vira .ogg (Vorbis, 44,1 kHz, mono, como as do PS4) e cada cena .MSF vira .ogg (44,1 kHz, mesmos
    canais), no caminho do PS4 (o PS3 junta tudo numa pasta so): o caminho certo e achado pelo nome do arquivo entre os
    .ogg _eng do jogo, inclusive os raros nomes em comum com pacotes Year 2;
  - a atualizacao do Wii U fornece faixas nativas em _spa / _ita para o PATCH da base e a wave 1; elas entram quando
    o jogo alvo tem a fala inglesa e ainda nao tem a faixa localizada;
  - \\audio\\localisation.txt do jogo com Spanish SPA e Italian ITA ligados.
--wiiu extrai textos, faixas nativas do PATCH e vozes SPA/ITA das waves 1, 2, 3, 3b, 4 e 5 da atualizacao v352.
--wiiu-dlc extrai as vozes nativas das DLCs Wii U 10-14 (Adventure Time, A-Team, Ghostbusters, Harry Potter e
Mission: Impossible); tambem mapeia os nomes da languagepack Wii U 15 para todos os caminhos ingleses correspondentes
no jogo alvo (incluindo base, pacotes e charcache). Faixas que ja existem no jogo alvo nao sao duplicadas no mod.
Nenhum audio de outra lingua e usado como fallback.

Precisa de vgmstream-cli (decodifica o .CBX) e ffmpeg com libvorbis.
Textos (4.5.1): o pacote do PS3 nao traz textos (o text.csv dele so tem o cabecalho). Os textos em castelhano e italiano
vem do text.csv da atualizacao do Wii U (v352, EUR), que tem os mesmos rotulos do PS4 1.24: --wiiu poe ele em
<mod>\\textos\\text.csv, e o mods.py usa dali as colunas que faltam no text.csv do jogador.

uso: python idiomas_ps3.py [--pacote DLC15.DAT.zip|PASTA] [--wiiu ATUALIZACAO_WIIU.part1.rar|PASTA|PATCH.DAT]
     [--wiiu-dlc DLCs_WIIU.part1.rar|PASTA]
     --app0 JOGO [--patch PASTA] --saida PORT\\mods\\idiomas_ps3_es_it
     [--vgmstream vgmstream-cli.exe] [--ffmpeg ffmpeg.exe] [--linguas spa,ita] [--tarefas N]
Linhas: CONVERTIDO <n>, VOZES <fonte> ..., PRONTO <pasta>, AVISO ..., ERRO ...
"""
import argparse
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path[:0] = [os.path.join(HERE, '..'), os.path.join(HERE, '..', 'nu2_shader_extractor')]
import nu2dat  # noqa: E402
import nu2toc  # noqa: E402
from game_regions import find_patch  # noqa: E402

PACK_ROOT = 'ADDITIONALCONTENT/OPUS_LANGUAGEPACK/AUDIO/'
# fala ou cena do PS4: <pasta>\audio\vo\dx\...\<nome>_<lingua>.ogg ou <pasta>\audio\streams\cutscenes\...
DIALOGUE = re.compile(r'^(.*\\audio\\(?:vo\\dx|streams\\cutscenes)\\.*)_([a-z]{3})\.ogg$')
# pacotes do ano 2: as configuracoes deles nao tem Localise "Spa"/"Ita" (o jogo toca o ingles)
YEAR2 = re.compile(r'^\\additionalcontent\\opus_')
LOCALISATION = '\\audio\\localisation.txt'
LOCALISATION_ON = {'spa': ('Spanish', 'SPA'), 'ita': ('Italian', 'ITA')}
NO_WINDOW = 0x08000000 if os.name == 'nt' else 0


def say(text):
    print(text, flush=True)


# ---------------------------------------------------------------- arquivos do jogo (PS4)
def game_files(app0, patch, addcont=''):
    """{nome em minusculas: (.DAT, linha do toc)}; a atualizacao vence o jogo base e, entre pacotes, PATCH* vence."""
    dats = {}
    for layer in [app0] + ([patch] if patch else []):
        for chunk in sorted(os.listdir(os.path.join(layer, 'data'))) if os.path.isdir(os.path.join(layer, 'data')) else []:
            folder = os.path.join(layer, 'data', chunk)
            if os.path.isdir(folder):
                for f in os.listdir(folder):
                    if f.upper().endswith('.DAT'):
                        dats[f.upper()[:-4]] = os.path.join(folder, f)
    if addcont and os.path.isdir(addcont):
        for base in sorted(os.listdir(addcont), key=str.lower):
            folder = os.path.join(addcont, base)
            if not os.path.isdir(folder):
                continue
            for f in sorted(os.listdir(folder), key=str.lower):
                if f.upper().endswith('.DAT2'):
                    dats[f.upper()[:-5]] = os.path.join(folder, f)
    files = {}
    for pack in sorted(dats, key=lambda p: (p.startswith('PATCH'), p)):  # PATCH por ultimo = vence
        try:
            rows = nu2toc.read_toc(dats[pack])
        except Exception as e:
            say('AVISO tabela de %s nao lida (%s)' % (pack, e))
            continue
        for row in rows:
            files[row[0].lower()] = (dats[pack], row)
    return files


def read_game_file(entry):
    path, (_name, usize, zsize, offset, packed) = entry
    with open(path, 'rb') as f:
        f.seek(offset)
        data = f.read(zsize)
    return nu2dat.unpack(data, usize) if packed else data


# ---------------------------------------------------------------- pacote do PS3
class Source:
    """O DLC15 do PS3 como .zip ou ja extraido (pasta com ADDITIONALCONTENT\\OPUS_LANGUAGEPACK)."""

    def __init__(self, path):
        self.zip = zipfile.ZipFile(path) if zipfile.is_zipfile(path) else None
        self.folder = None if self.zip else path
        if self.zip:
            names = self.zip.namelist()
        else:
            names = []
            for base, _, files in os.walk(path):
                for f in files:
                    names.append(os.path.relpath(os.path.join(base, f), path).replace('\\', '/'))
        prefix = next((n[:n.upper().find(PACK_ROOT) + len(PACK_ROOT)] for n in names if PACK_ROOT in n.upper()), None)
        if prefix is None:
            raise ValueError('nao parece o DLC15 do PS3 (falta %s)' % PACK_ROOT)
        self.items = [n for n in names if n.startswith(prefix) and not n.endswith('/')]
        self.prefix = prefix

    def extract(self, name, dest):
        if self.zip:
            with self.zip.open(name) as src, open(dest, 'wb') as out:
                shutil.copyfileobj(src, out, 1 << 20)
        else:
            shutil.copyfile(os.path.join(self.folder, name), dest)


def ps3_lines(source, langs):
    """[(arquivo no pacote, lingua, nome-base em minusculas sem a lingua, tipo cbx|msf)]."""
    out = []
    for name in source.items:
        m = re.match(r'^(.*)_([A-Za-z]{3})\.(CBX|MSF)$', name.rsplit('/', 1)[-1], re.IGNORECASE)
        if m and m.group(2).lower() in langs:
            out.append((name, m.group(2).lower(), m.group(1).lower(), m.group(3).lower()))
    return out


# ---------------------------------------------------------------- conversao
def run(cmd):
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, creationflags=NO_WINDOW)
    if r.returncode:
        raise RuntimeError((r.stderr or r.stdout).decode('utf-8', 'replace').strip().splitlines()[-1:] or ['falhou'])


def convert(source, item, dest, tools, work):
    """.CBX (vgmstream -> wav) ou .MSF (ffmpeg direto) -> .ogg Vorbis 44,1 kHz com os canais do original."""
    name, _lang, _stem, kind = item
    fd, raw = tempfile.mkstemp(suffix='.' + kind, dir=work)
    os.close(fd)
    wav = raw + '.wav'
    part = dest + '.part'
    try:
        source.extract(name, raw)
        audio_in = raw
        if kind == 'cbx':
            run([tools['vgmstream'], '-o', wav, raw])
            audio_in = wav
        os.makedirs(os.path.dirname(dest), exist_ok=True)
        run([tools['ffmpeg'], '-v', 'error', '-y', '-i', audio_in, '-ar', '44100', '-c:a', 'libvorbis', '-q:a', '4',
             '-f', 'ogg', part])
        os.replace(part, dest)
    finally:
        for p in (raw, wav, part):
            if os.path.exists(p):
                os.remove(p)


def find_tool(given, names, extra_dirs=()):
    if given:
        return given
    for n in names:
        found = shutil.which(n)
        if found:
            return found
    for d in extra_dirs:
        for n in names:
            p = os.path.join(d, n)
            if os.path.isfile(p):
                return p
    return None


# ---------------------------------------------------------------- vozes (PS3)
def build_voices(args):
    langs = [l.strip().lower() for l in args.linguas.split(',') if l.strip()]
    for l in langs:
        if l not in ('spa', 'ita'):
            raise ValueError('lingua sem suporte: %s (use spa, ita)' % l)
    tools = {
        'vgmstream': find_tool(args.vgmstream, ['vgmstream-cli.exe', 'vgmstream-cli'],
                               [os.path.join(HERE, '..', 'vgmstream')]),
        'ffmpeg': find_tool(args.ffmpeg, ['ffmpeg.exe', 'ffmpeg']),
    }
    for k, v in tools.items():
        if not v or not os.path.isfile(v):
            raise ValueError('%s nao encontrado (use --%s)' % (k, k))
    patch = args.patch or find_patch(args.app0)
    say('lendo as tabelas do jogo...')
    files = game_files(args.app0, patch, args.addcont)
    # nome-base -> caminhos do PS4 onde a fala existe em ingles; mantem OPUS em separado para evitar cruzar packs.
    homes, year2_homes, have = {}, {}, {}
    for name in files:
        m = DIALOGUE.match(name)
        if not m:
            continue
        stem, lang = m.groups()
        have.setdefault(stem, set()).add(lang)
        if lang == 'eng':
            target = year2_homes if YEAR2.match(stem) else homes
            target.setdefault(stem.rsplit('\\', 1)[1], []).append(stem)
    if not homes:
        raise ValueError('nenhuma fala do jogo encontrada em %s (e a pasta do jogo do PS4?)' % args.app0)

    source = Source(args.pacote)
    lines = ps3_lines(source, langs)
    say('pacote do PS3: %d falas/cenas em %s' % (len(lines), ', '.join(langs)))
    out = os.path.abspath(args.saida)
    work = tempfile.mkdtemp(prefix='idiomas_ps3_')
    jobs, homeless = [], 0
    for item in lines:
        _name, lang, base, _kind = item
        # When the Wii U languagepack is supplied it has these same rare Year 2 lines as native Oggs; use it instead of
        # transcoding the duplicate PS3 CBX into a different Ogg and colliding with the native source.
        candidates = homes.get(base, []) + ([] if args.wiiu_dlc else year2_homes.get(base, []))
        targets = [s for s in candidates if lang not in have.get(s, ())]
        if not candidates:
            homeless += 1
        for stem in targets:
            jobs.append((item, os.path.join(out, (stem + '_' + lang + '.ogg').lstrip('\\'))))
    if homeless:
        say('AVISO %d falas do PS3 sem lugar no jogo do PS4 (ficam de fora)' % homeless)
    # a mesma fala em dois lugares: converte uma vez e copia
    first, copies = {}, []
    for item, dest in jobs:
        if item[0] in first:
            copies.append((first[item[0]], dest))
        else:
            first[item[0]] = dest
    todo = [(item, dest) for item, dest in jobs if first[item[0]] == dest and not os.path.isfile(dest)]
    say('convertendo %d arquivos (%d ja prontos)...' % (len(todo), len(first) - len(todo)))
    done, errors = 0, 0
    local = threading.local()  # um leitor por thread: o mesmo ZipFile nao le de duas threads ao mesmo tempo

    def task(item, dest):
        if not hasattr(local, 'source'):
            local.source = Source(args.pacote)
        convert(local.source, item, dest, tools, work)
    try:
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.tarefas) as pool:
            futures = {pool.submit(task, item, dest): item for item, dest in todo}
            for fut in concurrent.futures.as_completed(futures):
                try:
                    fut.result()
                    done += 1
                except Exception as e:
                    errors += 1
                    say('AVISO %s: %s' % (futures[fut][0], e))
                if done % 250 == 0 and done:
                    say('CONVERTIDO %d/%d' % (done, len(todo)))
    finally:
        shutil.rmtree(work, ignore_errors=True)
    for src, dest in copies:
        if os.path.isfile(src) and not os.path.isfile(dest):
            os.makedirs(os.path.dirname(dest), exist_ok=True)
            shutil.copyfile(src, dest)
    say('CONVERTIDO %d (erros: %d, copias: %d)' % (done, errors, len(copies)))

    # localisation.txt: liga Spanish / Italian (o jogo escolhe a lingua do audio por este arquivo)
    entry = files.get(LOCALISATION)
    if not entry:
        raise ValueError('%s nao encontrado no jogo' % LOCALISATION)
    text = read_game_file(entry).decode('latin-1')
    for lang in langs:
        word, code = LOCALISATION_ON[lang]
        # o arquivo do jogo tem fim de linha \r\n: o $ do MULTILINE so casa antes do \n
        pattern = re.compile(r'^[ \t]*;[ \t]*(%s[ \t]+%s)[ \t]*(?=\r?$)' % (word, code), re.IGNORECASE | re.MULTILINE)
        if pattern.search(text):
            text = pattern.sub(r'\1', text)
        elif not re.search(r'^[ \t]*%s[ \t]+%s' % (word, code), text, re.IGNORECASE | re.MULTILINE):
            text = text.rstrip('\r\n') + '\r\n%-16s%s\r\n' % (word, code)
    dest = os.path.join(out, LOCALISATION.lstrip('\\'))
    os.makedirs(os.path.dirname(dest), exist_ok=True)
    with open(dest, 'wb') as f:
        f.write(text.encode('latin-1'))
    return 1 if errors else 0


# ---------------------------------------------------------------- textos (Wii U)
WIIU_TEXT = '\\stuff\\text\\text.csv'
TEXT_REFERENCE = os.path.join('textos', 'text.csv')  # o mods.py procura este arquivo nas pastas de mod
WIIU_STORY_DLC = tuple('DLC%d.DAT2' % n for n in range(10, 15))
WIIU_STORY_PATH = re.compile(r'^\\additionalcontent\\opus_(?:adventuretime|ateam|ghostbusters|harrypotter|missionimpossible)\\', re.IGNORECASE)
WIIU_LANGUAGEPACK_DLC = 'DLC15.DAT2'
WIIU_CHARACTER_DLC = ('DLC9.DAT', 'DLC16.DAT', 'DLC21.DAT', 'DLC24.DAT', 'DLC27.DAT', 'DLC30.DAT')
WIIU_CHARACTER_PATH = re.compile(r'^\\additionalcontent\\opus_tagcharswave(?:1|2|3|3b|4|5)\\', re.IGNORECASE)
WIIU_PATCH_PATH = re.compile(r'^\\audio\\(?:vo\\dx|streams\\cutscenes)\\', re.IGNORECASE)


def wiiu_dat_files(path, wanted, tools_7z):
    """Retorna DATs desejados de uma pasta, DAT individual ou arquivo multi-volume do Wii U."""
    wanted = {name.upper() for name in wanted}
    if os.path.isdir(path):
        found = {}
        for base, _, names in os.walk(path):
            for name in names:
                if name.upper() in wanted and name.upper() not in found:
                    found[name.upper()] = os.path.join(base, name)
        return found, None
    if path.upper().endswith(('.DAT', '.DAT2')):
        name = os.path.basename(path).upper()
        return ({name: path} if name in wanted else {}), None
    if not tools_7z:
        raise ValueError('7z.exe nao encontrado para abrir %s (use --7z)' % path)
    listing = subprocess.run([tools_7z, 'l', '-slt', path], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              creationflags=NO_WINDOW)
    details = (listing.stdout + b'\n' + listing.stderr).decode('utf-8', 'replace')
    members = []
    for line in details.splitlines():
        if line.startswith('Path = '):
            member = line[7:].strip()
            if os.path.basename(member.replace('\\', '/')).upper() in wanted:
                members.append(member)
    by_name = {os.path.basename(member.replace('\\', '/')).upper(): member for member in members}
    if not by_name:
        raise ValueError('nenhum DAT esperado encontrado em %s (procurados: %s)' %
                         (path, ', '.join(sorted(wanted))))
    work = tempfile.mkdtemp(prefix='idiomas_wiiu_')
    say('extraindo %d DAT(s) do Wii U...' % len(by_name))
    subprocess.run([tools_7z, 'e', '-y', '-o' + work, path] + [by_name[n] for n in sorted(by_name)],
                   stdout=subprocess.PIPE, stderr=subprocess.PIPE, creationflags=NO_WINDOW)
    found = {name: os.path.join(work, name) for name in by_name
             if os.path.isfile(os.path.join(work, name)) and os.path.getsize(os.path.join(work, name)) > 0}
    if len(found) != len(by_name):
        shutil.rmtree(work, ignore_errors=True)
        raise ValueError('7z nao extraiu todos os DATs de %s (encontrados: %s)' % (path, ', '.join(sorted(found))))
    return found, work


def wiiu_text(dat, out):
    """4.5.1: o text.csv da atualizacao do Wii U (v352, EUR) tem todos os textos nas 13 linguas, castelhano e italiano
    inclusive, com os mesmos rotulos do PS4 1.24. Vai para <mod>\\textos\\text.csv (fora das pastas do jogo: o mods.py
    usa so as colunas que faltam no text.csv do jogador)."""
    import ttinflate
    row = next((r for r in nu2toc.read_toc(dat) if r[0].lower() == WIIU_TEXT), None)
    if not row:
        raise ValueError('%s sem %s' % (dat, WIIU_TEXT))
    _name, usize, zsize, offset, packed = row
    with open(dat, 'rb') as f:
        f.seek(offset)
        raw = f.read(zsize)
    data = ttinflate.unpack(raw, usize) if packed else raw
    if len(data) != usize:
        raise ValueError('text.csv do Wii U incompleto (%d de %d bytes)' % (len(data), usize))
    header = data.split(b'\n', 1)[0].decode('utf-8', 'replace').upper()
    if '"SPANISH"' not in header or '"ITALIAN"' not in header:
        raise ValueError('o text.csv do Wii U nao tem as colunas SPANISH / ITALIAN')
    dest = os.path.join(out, TEXT_REFERENCE)
    os.makedirs(os.path.dirname(dest), exist_ok=True)
    with open(dest + '.part', 'wb') as f:
        f.write(data)
    os.replace(dest + '.part', dest)
    say('TEXTOS %s (%d bytes)' % (dest, len(data)))


def wiiu_native_voices(dats, dlcs, path_filter, out, app0, patch, addcont, langs, label):
    """Instala faixas nativas SPA/ITA quando o PS4 tem a fala inglesa e ainda nao tem a faixa localizada."""
    files = game_files(app0, patch, addcont)
    written = {lang: 0 for lang in langs}
    already = {lang: 0 for lang in langs}
    for dlc in dlcs:
        dat = dats.get(dlc)
        if not dat:
            continue
        for name, usize, zsize, offset, packed in nu2toc.read_toc(dat):
            path = name.lower()
            match = DIALOGUE.match(path)
            if not match or not path_filter.match(path):
                continue
            _stem, lang = match.groups()
            if lang not in langs:
                continue
            english = path[:-8] + '_eng.ogg'
            if english not in files:
                continue
            # Os DLCs PS4 ja incluem estas faixas; nao as duplica no mod.
            if path in files:
                already[lang] += 1
                continue
            with open(dat, 'rb') as f:
                f.seek(offset)
                raw = f.read(zsize)
            data = nu2dat.unpack(raw, usize) if packed else raw
            if len(data) != usize or not data.startswith(b'OggS'):
                raise ValueError('voz Wii U invalida: %s em %s' % (path, dlc))
            dest = os.path.join(out, path.lstrip('\\').replace('\\', os.sep))
            os.makedirs(os.path.dirname(dest), exist_ok=True)
            if os.path.exists(dest):
                with open(dest, 'rb') as f:
                    if f.read() != data:
                        raise ValueError('o mod ja tem uma faixa diferente em %s; nao vou sobrescreve-la' % path)
                written[lang] += 1
                continue
            with open(dest + '.part', 'wb') as f:
                f.write(data)
            os.replace(dest + '.part', dest)
            written[lang] += 1
    say('VOZES %s (novas no mod): %s; ja presentes no PS4: %s' %
        (label, ', '.join('%s=%d' % (lang.upper(), count) for lang, count in sorted(written.items())),
         ', '.join('%s=%d' % (lang.upper(), count) for lang, count in sorted(already.items()))))
    return written, already


def wiiu_languagepack_voices(dat, out, app0, patch, addcont, langs):
    """Mapeia nomes da languagepack Wii U para todos os caminhos com uma fala inglesa correspondente no jogo alvo."""
    files = game_files(app0, patch, addcont)
    targets = {}
    for path in files:
        match = DIALOGUE.match(path)
        if match and match.group(2) == 'eng':
            audio = path[path.find('\\audio\\'):]
            targets.setdefault(audio[:-8], []).append(path[:-8])
    written = {lang: 0 for lang in langs}
    already = {lang: 0 for lang in langs}
    replaced_fallback = {lang: 0 for lang in langs}
    preserved = {lang: 0 for lang in langs}
    for name, usize, zsize, offset, packed in nu2toc.read_toc(dat):
        path = name.lower()
        match = DIALOGUE.match(path)
        if not match or not path.startswith('\\additionalcontent\\opus_languagepack\\'):
            continue
        _stem, lang = match.groups()
        if lang not in langs:
            continue
        audio = path[path.find('\\audio\\'):]
        for stem in targets.get(audio[:-8], ()):
            if stem + '_eng.ogg' not in files:
                continue
            localized = stem + '_' + lang + '.ogg'
            if localized in files:
                continue
            with open(dat, 'rb') as f:
                f.seek(offset)
                raw = f.read(zsize)
            data = nu2dat.unpack(raw, usize) if packed else raw
            if len(data) != usize or not data.startswith(b'OggS'):
                raise ValueError('voz Wii U invalida: %s' % path)
            dest = os.path.join(out, localized.lstrip('\\').replace('\\', os.sep))
            os.makedirs(os.path.dirname(dest), exist_ok=True)
            if os.path.exists(dest):
                with open(dest, 'rb') as f:
                    existing = f.read()
                if existing == data:
                    already[lang] += 1
                    continue
                donors = ('mex', 'eng') if lang == 'spa' else ('eng',)
                donor = next((files.get(stem + '_' + code + '.ogg') for code in donors
                              if files.get(stem + '_' + code + '.ogg')), None)
                if not donor or existing != read_game_file(donor):
                    preserved[lang] += 1
                    continue
                with open(dest + '.part', 'wb') as f:
                    f.write(data)
                os.replace(dest + '.part', dest)
                replaced_fallback[lang] += 1
                continue
            else:
                with open(dest + '.part', 'wb') as f:
                    f.write(data)
                os.replace(dest + '.part', dest)
                written[lang] += 1
    say('VOZES Wii U languagepack (novas): %s; iguais ja presentes: %s; fallback antigo substituido por faixa nativa: %s; '
        'outra faixa preexistente preservada: %s' %
        (', '.join('%s=%d' % (lang.upper(), count) for lang, count in sorted(written.items())),
         ', '.join('%s=%d' % (lang.upper(), count) for lang, count in sorted(already.items())),
         ', '.join('%s=%d' % (lang.upper(), count) for lang, count in sorted(replaced_fallback.items())),
         ', '.join('%s=%d' % (lang.upper(), count) for lang, count in sorted(preserved.items()))))
    return written


def build(args):
    if not args.pacote and not args.wiiu and not args.wiiu_dlc:
        raise ValueError('use --pacote, --wiiu e/ou --wiiu-dlc para indicar fontes de localizacao')
    out = os.path.abspath(args.saida)
    code = build_voices(args) if args.pacote else 0
    if args.wiiu:
        tool = find_tool(args.sete_z, ['7z.exe', '7z'], [os.path.join(HERE, '..', '7zip')])
        dats, work = wiiu_dat_files(args.wiiu, ('PATCH.DAT',) + WIIU_CHARACTER_DLC, tool)
        try:
            if 'PATCH.DAT' in dats:
                wiiu_text(dats['PATCH.DAT'], out)
            elif not any(dlc in dats for dlc in WIIU_CHARACTER_DLC):
                raise ValueError('PATCH.DAT ou DLCs de voz do Ano 2 do Wii U nao encontrados')
            langs = [l.strip().lower() for l in args.linguas.split(',') if l.strip()]
            if any(lang not in ('spa', 'ita') for lang in langs):
                raise ValueError('linguas sem suporte: use spa,ita')
            if 'PATCH.DAT' in dats:
                wiiu_native_voices(dats, ('PATCH.DAT',), WIIU_PATCH_PATH, out, args.app0,
                                   args.patch or find_patch(args.app0), args.addcont, langs, 'Wii U base PATCH')
            wiiu_native_voices(dats, WIIU_CHARACTER_DLC, WIIU_CHARACTER_PATH, out, args.app0,
                               args.patch or find_patch(args.app0), args.addcont, langs, 'Wii U character waves 1-5')
        finally:
            if work:
                shutil.rmtree(work, ignore_errors=True)
    if args.wiiu_dlc:
        tool = find_tool(args.sete_z, ['7z.exe', '7z'], [os.path.join(HERE, '..', '7zip')])
        dats, work = wiiu_dat_files(args.wiiu_dlc, WIIU_STORY_DLC + (WIIU_LANGUAGEPACK_DLC,), tool)
        try:
            if not any(dlc in dats for dlc in WIIU_STORY_DLC + (WIIU_LANGUAGEPACK_DLC,)):
                raise ValueError('DLC10.DAT2 a DLC14.DAT2 nao encontrados em %s' % args.wiiu_dlc)
            langs = [l.strip().lower() for l in args.linguas.split(',') if l.strip()]
            if any(lang not in ('spa', 'ita') for lang in langs):
                raise ValueError('linguas sem suporte: use spa,ita')
            if any(dlc in dats for dlc in WIIU_STORY_DLC):
                wiiu_native_voices(dats, WIIU_STORY_DLC, WIIU_STORY_PATH, out, args.app0,
                                   args.patch or find_patch(args.app0), args.addcont, langs, 'Wii U Year 2 story packs')
            if WIIU_LANGUAGEPACK_DLC in dats:
                wiiu_languagepack_voices(dats[WIIU_LANGUAGEPACK_DLC], out, args.app0,
                                         args.patch or find_patch(args.app0), args.addcont, langs)
        finally:
            if work:
                shutil.rmtree(work, ignore_errors=True)
    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, 'LEIA-ME.txt'), 'w', encoding='utf-8') as f:
        f.write('Vozes do PS3 (DLC15), textos em castelhano e italiano e faixas nativas do Wii U para a base, waves de '
                'personagens 1-5, DLCs de historia 10-14 e caminhos de fala correspondentes da languagepack DLC15. '
                'Faixas que ja existem no jogo alvo nao sao duplicadas. Outros packs sem fonte nativa continuam sem '
                'dublagem; nenhum idioma e usado como fallback.\n'
                'Gerado por tools\\setup\\idiomas_ps3.py.\nNo launcher: Configuracoes > Jogo > Idioma = Espanol '
                '(Castellano) ou Italiano.\nPara desligar, ponha o nome desta pasta no mods\\desligados.txt.\n\n'
                'PS3 DLC15 voices and native Wii U voices/text, built by tools\\setup\\idiomas_ps3.py. Native audio is '
                'included for the base PATCH, character waves 1-5, story DLCs 10-14, and matching paths from the DLC15 '
                'languagepack. Tracks already present in the target game are not duplicated. Other packs without a native source '
                'remain undubbed. No other language is used as a fallback. '
                '\nIn the launcher: Settings > Game > Language = Espanol (Castellano) or '
                'Italiano.\nTo turn it off, add this folder name to mods\\desligados.txt.\n')
    say('PRONTO %s' % out)
    return code


def main():
    parser = argparse.ArgumentParser(description='LEGO Dimensions PC: vozes PS3/Wii U e textos em castelhano / italiano')
    parser.add_argument('--pacote', default='', help='DLC15 do PS3 (.zip ou pasta extraida): as vozes')
    parser.add_argument('--wiiu', default='', help='atualizacao do Wii U (.rar, pasta ou DAT): textos, PATCH e waves 1-5')
    parser.add_argument('--wiiu-dlc', default='', help='DLCs do Wii U: vozes nativas de historia DLC10-DLC15')
    parser.add_argument('--7z', dest='sete_z', default='', help='7z.exe (para abrir o .rar do Wii U)')
    parser.add_argument('--app0', required=True, help='pasta do jogo do PS4 (CUSA01176 / CUSA00935)')
    parser.add_argument('--patch', default='', help='pasta da atualizacao (padrao: achada sozinha)')
    parser.add_argument('--addcont', default='', help='pasta de DLCs PS4 (necessaria para mapear falas do Ano 2)')
    parser.add_argument('--saida', required=True, help='pasta do mod (ex. <port>\\mods\\idiomas_ps3_es_it)')
    parser.add_argument('--vgmstream', default='')
    parser.add_argument('--ffmpeg', default='')
    parser.add_argument('--linguas', default='spa,ita')
    parser.add_argument('--tarefas', type=int, default=max(1, (os.cpu_count() or 2) - 1))
    args = parser.parse_args()
    try:
        return build(args)
    except (OSError, ValueError, zipfile.BadZipFile) as e:
        say('ERRO %s' % e)
        return 2


if __name__ == '__main__':
    sys.exit(main())
