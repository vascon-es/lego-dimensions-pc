#version 450
// HDR nativo, passo 1 de 3: estatisticas por bloco da tela (grade, ex.: 32x18; 8x8 pontos por bloco).
//   r: media de log2(luma SDR / luma da cena) nos tons medios, onde o tonemap do jogo ainda e quase linear
//      (escala entre a cena HDR e a imagem SDR; hdr_reduce.frag junta a grade num valor so)
//   g: fracao dos pontos que valeram para r
//   b: luma media do SDR no bloco (linear): o "entorno" com que hdr_delta.frag compara cada pixel
//   a: diferenca media (gama) entre a imagem antes e depois da malha de distorcao da tela do jogo. Parada, a malha e
//      a identidade; numa cena de corte ela amplia a imagem, e entao a cena HDR nao corresponde mais pixel a pixel.
#extension GL_GOOGLE_include_directive : require
#include "hdr_common.glsl"

layout(set = 0, binding = 0) uniform sampler2D sdr_image;   // imagem SDR antes da interface (gama 2.2)
layout(set = 0, binding = 1) uniform sampler2D scene_image; // cena HDR que o tonemap do jogo leu
layout(set = 0, binding = 2) uniform sampler2D warp_before; // imagem que entrou na malha de distorcao (ou a SDR)
layout(set = 0, binding = 3) uniform sampler2D warp_after;  // a que saiu dela (ou a SDR)
layout(push_constant) uniform Constants {
    vec4 size;   // largura e altura das imagens, largura e altura da grade
    vec4 band;   // luma SDR minima e maxima consideradas para r (linear), -, -
    vec4 unused0, unused1;
} pc;

layout(location = 0) out vec4 result;

void main() {
    vec2 cell = floor(gl_FragCoord.xy);
    vec2 block = pc.size.xy / pc.size.zw;
    ivec2 last = ivec2(pc.size.xy) - 1;
    float sum = 0.0, count = 0.0, mean = 0.0, warp = 0.0;
    for (int y = 0; y < 8; ++y) {
        for (int x = 0; x < 8; ++x) {
            ivec2 p = clamp(ivec2((cell + (vec2(x, y) + 0.5) / 8.0) * block), ivec2(0), last);
            float ys = Luma(DecodeSdr(texelFetch(sdr_image, p, 0).rgb));
            mean += ys;
            warp += Max3(abs(texelFetch(warp_before, p, 0).rgb - texelFetch(warp_after, p, 0).rgb));
            vec3 hdr = texelFetch(scene_image, p, 0).rgb;
            if (!Finite(hdr)) {
                continue;
            }
            float yh = Luma(max(hdr, vec3(0.0)));
            if (ys > pc.band.x && ys < pc.band.y && yh > 1e-6) {
                sum += log2(ys / yh);
                count += 1.0;
            }
        }
    }
    result = vec4(count > 0.0 ? sum / count : 0.0, count / 64.0, mean / 64.0, warp / 64.0);
}
