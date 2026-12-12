"""Vozes em espanhol (castelhano) e italiano do pacote de idioma do PS3 (DLC15, OPUS_LanguagePack) para o port.

O LEGO Dimensions do PS4 so tem vozes em ingles, frances, alemao, dinamarques e espanhol latino (MEX); as configuracoes
de audio do jogo base e dos pacotes de nivel do ano 1 ja dizem Localise "Spa" / "Ita", mas os arquivos nunca vieram e o
\\audio\\localisation.txt do PS4 deixa Spanish / Italian comentados (o jogo cai no ingles). No PS3 essas vozes vinham num
DLC gratuito, o DLC15 (EU_DLC15, OPUS_LanguagePack), com as falas em .CBX (Chatterbox da TT) e as cenas em .MSF.

Este script monta, a partir desse DLC do PS3, um mod de arquivos soltos que o mods.py ja sabe carregar (os arquivos
novos entram na tabela do PATCH):
  - cada fala .CBX vira .ogg (Vorbis, 44,1 kHz, mono, como as do PS4) e cada cena .MSF vira .ogg (44,1 kHz, mesmos
    canais), no caminho do PS4 (o PS3 junta tudo numa pasta so; no PS4 as falas dos pacotes de nivel ficam em
    \\additionalcontent\\releaseN\\...): o caminho certo e achado pelo nome do arquivo, entre os .ogg _eng do jogo;
  - falas que o jogo espera em _spa / _ita (configuracao com Localise) mas que o pacote do PS3 nao tem ganham uma copia
    da versao MEX (espanhol) ou ENG (italiano), para nao ficarem mudas;
  - \\audio\\localisation.txt do jogo com Spanish SPA e Italian ITA ligados.
Os pacotes do ano 2 (\\additionalcontent\\opus_*) nao dizem Localise "Spa"/"Ita": la o jogo usa o ingles sozinho.

Precisa de vgmstream-cli (decodifica o .CBX) e ffmpeg com libvorbis.
Textos (4.5.1): o pacote do PS3 nao traz textos (o text.csv dele so tem o cabecalho). Os textos em castelhano e italiano
vem do text.csv da atualizacao do Wii U (v352, EUR), que tem os mesmos rotulos do PS4 1.24: --wiiu poe ele em
<mod>\\textos\\text.csv, e o mods.py usa dali as colunas que faltam no text.csv do jogador.

uso: python idiomas_ps3.py [--pacote DLC15.DAT.zip|PASTA] [--wiiu ATUALIZACAO_WIIU.part1.rar|PASTA|PATCH.DAT]
     --app0 JOGO [--patch PASTA] --saida PORT\\mods\\idiomas_ps3_es_it
     [--vgmstream vgmstream-cli.exe] [--ffmpeg ffmpeg.exe] [--linguas spa,ita] [--tarefas N]
Linhas: CONVERTIDO <n>, COPIA <n>, PRONTO <pasta>, AVISO ..., ERRO ...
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
# lingua que falta -> de qual lingua do PS4 vem a copia
FALLBACK = {'spa': ('mex', 'eng'), 'ita': ('eng',)}
LOCALISATION = '\\audio\\localisation.txt'
LOCALISATION_ON = {'spa': ('Spanish', 'SPA'), 'ita': ('Italian', 'ITA')}
NO_WINDOW = 0x08000000 if os.name == 'nt' else 0


def say(text):
    print(text, flush=True)


# ---------------------------------------------------------------- arquivos do jogo (PS4)
def game_files(app0, patch):
    """{nome em minusculas: (.DAT, linha do toc)}; a atualizacao vence o jogo base e, entre pacotes, PATCH* vence."""
    dats = {}
    for layer in [app0] + ([patch] if patch else []):
        for chunk in sorted(os.listdir(os.path.join(layer, 'data'))) if os.path.isdir(os.path.join(layer, 'data')) else []:
            folder = os.path.join(layer, 'data', chunk)
            if os.path.isdir(folder):
                for f in os.listdir(folder):
                    if f.upper().endswith('.DAT'):
                        dats[f.upper()[:-4]] = os.path.join(folder, f)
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
        if l not in FALLBACK:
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
    files = game_files(args.app0, patch)
    # nome-base -> caminhos (sem a lingua) do PS4 onde a fala existe em ingles, fora dos pacotes do ano 2
    homes, have = {}, {}
    for name in files:
        m = DIALOGUE.match(name)
        if not m:
            continue
        stem, lang = m.groups()
        have.setdefault(stem, set()).add(lang)
        if lang == 'eng' and not YEAR2.match(stem):
            homes.setdefault(stem.rsplit('\\', 1)[1], []).append(stem)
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
        targets = [s for s in homes.get(base, []) if lang not in have.get(s, ())]
        if not homes.get(base):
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

    # falas que o jogo espera na lingua (Localise) e que nem o PS4 nem o PS3 tem: copia da MEX / ENG
    filled = 0
    made = {os.path.normcase(d) for _, d in jobs}
    for stem, present in sorted(have.items()):
        if 'eng' not in present or YEAR2.match(stem):
            continue
        for lang in langs:
            if lang in present:
                continue
            dest = os.path.join(out, (stem + '_' + lang + '.ogg').lstrip('\\'))
            if os.path.normcase(dest) in made or os.path.isfile(dest):
                continue
            donor = next((d for d in FALLBACK[lang] if d in present), None)
            if not donor:
                continue
            os.makedirs(os.path.dirname(dest), exist_ok=True)
            with open(dest + '.part', 'wb') as f:
                f.write(read_game_file(files[stem + '_' + donor + '.ogg']))
            os.replace(dest + '.part', dest)
            filled += 1
    say('COPIA %d falas sem versao do PS3 (espanhol <- MEX, italiano <- ENG)' % filled)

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


def wiiu_text(path, out, tools_7z):
    """4.5.1: o text.csv da atualizacao do Wii U (v352, EUR) tem todos os textos nas 13 linguas, castelhano e italiano
    inclusive, com os mesmos rotulos do PS4 1.24. Vai para <mod>\\textos\\text.csv (fora das pastas do jogo: o mods.py
    usa so as colunas que faltam no text.csv do jogador). path: PATCH.DAT do Wii U, a pasta (com content\\PATCH.DAT) ou
    o .rar / .7z (primeira parte) da atualizacao."""
    import ttinflate
    work = None
    try:
        dat = path
        if os.path.isdir(path):
            dat = next((os.path.join(b, f) for b, _, fs in os.walk(path) for f in fs if f.upper() == 'PATCH.DAT'), None)
        elif not path.upper().endswith('.DAT'):
            if not tools_7z:
                raise ValueError('7z.exe nao encontrado para abrir %s (use --7z)' % path)
            work = tempfile.mkdtemp(prefix='idiomas_wiiu_')
            say('extraindo o PATCH.DAT do Wii U...')
            subprocess.run([tools_7z, 'e', '-y', '-o' + work, path, '*\\content\\PATCH.DAT'], stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, creationflags=NO_WINDOW)  # volume final com erro de cabecalho e normal
            dat = os.path.join(work, 'PATCH.DAT')
        if not dat or not os.path.isfile(dat):
            raise ValueError('PATCH.DAT do Wii U nao encontrado em %s' % path)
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
    finally:
        if work:
            shutil.rmtree(work, ignore_errors=True)


def build(args):
    if not args.pacote and not args.wiiu:
        raise ValueError('use --pacote (vozes do PS3) e/ou --wiiu (textos do Wii U)')
    out = os.path.abspath(args.saida)
    code = build_voices(args) if args.pacote else 0
    if args.wiiu:
        wiiu_text(args.wiiu, out, find_tool(args.sete_z, ['7z.exe', '7z'], [os.path.join(HERE, '..', '7zip')]))
    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, 'LEIA-ME.txt'), 'w', encoding='utf-8') as f:
        f.write('Vozes (pacote de idioma do PS3, DLC15) e textos (atualizacao do Wii U) em espanhol castelhano e '
                'italiano, feitos pelo tools\\setup\\idiomas_ps3.py.\nNo launcher: Configuracoes > Jogo > Idioma = Espanol '
                '(Castellano) ou Italiano.\nPara desligar, ponha o nome desta pasta no mods\\desligados.txt.\n\n'
                'Castilian Spanish and Italian voices (PS3 language pack, DLC15) and texts (Wii U update), built by '
                'tools\\setup\\idiomas_ps3.py.\nIn the launcher: Settings > Game > Language = Espanol (Castellano) or '
                'Italiano.\nTo turn it off, add this folder name to mods\\desligados.txt.\n')
    say('PRONTO %s' % out)
    return code


def main():
    parser = argparse.ArgumentParser(description='LEGO Dimensions PC: vozes (PS3) e textos (Wii U) em castelhano / italiano')
    parser.add_argument('--pacote', default='', help='DLC15 do PS3 (.zip ou pasta extraida): as vozes')
    parser.add_argument('--wiiu', default='', help='atualizacao do Wii U (.rar, pasta ou PATCH.DAT): os textos')
    parser.add_argument('--7z', dest='sete_z', default='', help='7z.exe (para abrir o .rar do Wii U)')
    parser.add_argument('--app0', required=True, help='pasta do jogo do PS4 (CUSA01176 / CUSA00935)')
    parser.add_argument('--patch', default='', help='pasta da atualizacao (padrao: achada sozinha)')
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
