"""Gera src/render/hdr_spv.h (SPIR-V das passagens do HDR nativo) a partir de src/render/shaders/hdr_*.frag.

Usa o glslc do Vulkan SDK (como gerar_fsr1.py) ou, sem ele, o glslangValidator (variavel GLSLANG com o caminho do
executavel, ou no PATH). Rodar de novo depois de mudar qualquer hdr_*.frag / hdr_common.glsl.
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SRC = os.path.join(ROOT, 'src', 'render', 'shaders')
OUT = os.path.join(ROOT, 'src', 'render', 'hdr_spv.h')
SHADERS = [('kHdrExposureFrag', 'hdr_exposure.frag'), ('kHdrReduceFrag', 'hdr_reduce.frag'),
           ('kHdrDeltaFrag', 'hdr_delta.frag'), ('kHdrOutputFrag', 'hdr_output.frag')]


def compiler():
    sdk = os.environ.get('VULKAN_SDK')
    if sdk and os.path.isfile(os.path.join(sdk, 'Bin', 'glslc.exe')):
        return 'glslc', os.path.join(sdk, 'Bin', 'glslc.exe')
    if shutil.which('glslc'):
        return 'glslc', shutil.which('glslc')
    glslang = os.environ.get('GLSLANG') or shutil.which('glslangValidator') or shutil.which('glslang')
    if glslang and os.path.isfile(glslang):
        return 'glslang', glslang
    sys.exit('glslc / glslangValidator nao encontrado (instale o Vulkan SDK ou defina GLSLANG)')


def main():
    kind, tool = compiler()
    lines = ['// GERADO por tools/shaders/gerar_hdr.py a partir de src/render/shaders/hdr_*. Nao editar.',
             '#pragma once', '#include <cstdint>', '']
    with tempfile.TemporaryDirectory() as tmp:
        for name, file in SHADERS:
            out = os.path.join(tmp, file + '.spv')
            if kind == 'glslc':
                command = [tool, '-O', '--target-env=vulkan1.3', '-I', SRC, os.path.join(SRC, file), '-o', out]
            else:
                command = [tool, '-V', '--target-env', 'vulkan1.3', '-I' + SRC, os.path.join(SRC, file), '-o', out]
            subprocess.run(command, check=True, stdout=subprocess.DEVNULL)
            data = open(out, 'rb').read()
            words = struct.unpack('<%dI' % (len(data) // 4), data)
            lines.append('inline constexpr uint32_t %s[] = {' % name)
            for i in range(0, len(words), 8):
                lines.append('    ' + ', '.join('0x%08x' % w for w in words[i:i + 8]) + ',')
            lines.append('};')
            lines.append('')
            print('%s: %d palavras' % (file, len(words)))
    with open(OUT, 'w', newline='\n') as f:
        f.write('\n'.join(lines))
    print('->', OUT)


if __name__ == '__main__':
    main()
