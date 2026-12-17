#version 450
// HDR nativo: saida na janela (swapchain HDR10 / scRGB).
//   imagem do jogo ja pronta na janela (SDR: TAA / FSR / XeSS / ajustes de imagem) + acrescimo HDR (hdr_delta.frag)
//   -> nits (1.0 = paper white) -> curva suave so acima do joelho, ate o brilho maximo da tela
//   -> sobreposicoes do port (menus, pop-ups de trofeu, contador de FPS) no paper white, sem curva
//   -> PQ em BT.2020 (HDR10) ou linear BT.709 / 80 nits (scRGB).
#extension GL_GOOGLE_include_directive : require
#include "hdr_common.glsl"

layout(set = 0, binding = 0) uniform sampler2D window_image;  // SDR, tamanho da janela
layout(set = 0, binding = 1) uniform sampler2D overlay_image; // sobreposicoes do port (alfa pre-multiplicado)
layout(set = 0, binding = 2) uniform sampler2D delta_image;   // acrescimo HDR, resolucao de render
layout(push_constant) uniform Constants {
    vec4 rect;    // area da imagem do jogo na janela: x, y, largura, altura
    vec4 levels;  // paper white (nits), brilho maximo (nits), joelho da curva (nits), 0 = HDR10 / 1 = scRGB
    vec4 flags;   // acrescimo ligado, modo de diagnostico, -, -
    vec4 unused;
} pc;

layout(location = 0) out vec4 color;

// Acima do joelho a luminancia se aproxima do brilho maximo sem nunca passar (e sem degrau: derivada 1 no joelho).
vec3 RollOff(vec3 nits, float knee, float peak) {
    float y = Luma(nits);
    if (y <= knee || peak <= knee) {
        return nits;
    }
    float room = peak - knee;
    float mapped = knee + room * (1.0 - exp(-(y - knee) / room));
    return nits * (mapped / y);
}

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec3 linear = DecodeSdr(texelFetch(window_image, p, 0).rgb);
    vec2 uv = (gl_FragCoord.xy - pc.rect.xy) / pc.rect.zw;
    if (pc.flags.x > 0.5 && all(greaterThanEqual(uv, vec2(0.0))) && all(lessThanEqual(uv, vec2(1.0)))) {
        vec4 delta = texture(delta_image, uv);
        linear = max(linear + delta.rgb, vec3(0.0));
        if (pc.flags.y > 0.5 && pc.flags.y < 1.5) { // LD_HDR_DEBUG=1: verde = cena (ganha HDR), vermelho = interface
            linear = mix(linear * 0.25, vec3(1.0 - delta.a, delta.a, 0.0), 0.6);
        } else if (pc.flags.y > 1.5) { // LD_HDR_DEBUG=2: ganho (azul = pouco, verde = 2,8x, vermelho = 8x ou mais)
            float gain = log2(max(Luma(linear) / max(Luma(DecodeSdr(texelFetch(window_image, p, 0).rgb)), 1e-3), 1.0)) / 3.0;
            vec3 heat = gain < 0.5 ? mix(vec3(0.0, 0.0, 1.0), vec3(0.0, 1.0, 0.0), gain * 2.0)
                                   : mix(vec3(0.0, 1.0, 0.0), vec3(1.0, 0.0, 0.0), min(gain * 2.0 - 1.0, 1.0));
            linear = gain > 0.02 ? heat : linear * 0.3;
        }
    }
    float paper_white = pc.levels.x, peak = pc.levels.y;
    vec3 nits = RollOff(linear * paper_white, pc.levels.z, peak);

    vec4 overlay = texelFetch(overlay_image, p, 0);
    vec3 overlay_nits = overlay.a > 1e-4 ? DecodeSdr(overlay.rgb / overlay.a) * overlay.a * paper_white : vec3(0.0);
    nits = overlay_nits + nits * (1.0 - overlay.a);

    if (pc.levels.w < 0.5) {
        vec3 wide = max(Bt709ToBt2020(nits), vec3(0.0));
        float top = Max3(wide);
        if (top > peak) {
            wide *= peak / top; // cor saturada acima do maximo: mesma cor, menos brilho (sem virar outra cor)
        }
        color = vec4(PqEncode(wide), 1.0);
    } else {
        color = vec4(nits / 80.0, 1.0); // scRGB: 1.0 = 80 nits, primarias BT.709 (o Windows converte)
    }
}
