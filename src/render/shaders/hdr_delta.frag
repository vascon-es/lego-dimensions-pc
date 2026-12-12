#version 450
// HDR nativo, passo 3 de 3 (resolucao de render): quanto cada pixel da imagem SDR ganha na saida HDR.
//
// O jogo pre-expoe a luz: a cena RGBA16F fica quase toda em 0..1, e o brilho das luzes, telas, raios e magia vem do
// bloom e da curva do tonemap. Por isso a expansao junta tres coisas, so nos pixels da cena:
//   - realce: o maior canal SDR (linear) perto do maximo (a luz saturada conta: raio azul, laser vermelho);
//   - contraste local: o pixel bem mais claro que o entorno (bloco da grade de hdr_exposure.frag, filtrado) e
//     uma fonte de luz ou um reflexo; uma area grande e clara (parede branca, ceu) so ganha um pouco;
//   - a cena HDR, quando corresponde a imagem (hdr_reduce.frag): o que ela tem acima do SDR volta (luz cortada
//     pelo tonemap), puxando a cor de volta para a da cena nos realces fortes.
// Onde a interface desenhou (a imagem final difere da imagem antes da interface), o ganho some: o HUD, os textos e
// os menus ficam no paper white.
// Saida: (acrescimo linear em BT.709, 1.0 = paper white; visibilidade da cena = 1 - cobertura da interface).
#extension GL_GOOGLE_include_directive : require
#include "hdr_common.glsl"

layout(set = 0, binding = 0) uniform sampler2D final_image; // imagem com a interface
layout(set = 0, binding = 1) uniform sampler2D sdr_image;   // o mesmo alvo antes da interface
layout(set = 0, binding = 2) uniform sampler2D scene_image; // cena HDR lida pelo tonemap
layout(set = 0, binding = 3) uniform sampler2D scale_image; // 1x1 (hdr_reduce.frag)
layout(set = 0, binding = 4) uniform sampler2D stats;       // grade (hdr_exposure.frag): b = luma media do bloco
layout(push_constant) uniform Constants {
    vec4 knee;     // realce: maior canal SDR (linear) onde comeca e onde e total; cor da cena nos realces (0..1); -
    vec4 contrast; // pixel / entorno onde o contraste comeca e onde e total; ganho minimo de uma area clara (0..1); -
    vec4 ui;       // diferenca (gama) a partir da qual o pixel e interface: inicio, fim; ganho maximo (brilho maximo /
                   // paper white); 1 = a malha mexeu depois da interface (sem correspondencia: sem acrescimo)
    vec4 size;     // largura e altura da imagem, -, -
} pc;

layout(location = 0) out vec4 result;

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 info = texelFetch(scale_image, ivec2(0), 0);
    bool aligned = info.b > 0.5;
    if (!aligned && pc.ui.w > 0.5) {
        result = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    vec3 final_gamma = texelFetch(final_image, p, 0).rgb;
    vec3 sdr_gamma = texelFetch(sdr_image, p, 0).rgb;
    vec3 sdr = DecodeSdr(sdr_gamma);
    float y_sdr = Luma(sdr), m_sdr = Max3(sdr);

    // realce x contraste local -> fracao do ganho maximo
    float local = texture(stats, gl_FragCoord.xy / pc.size.xy).b;
    float highlight = smoothstep(pc.knee.x, pc.knee.y, m_sdr);
    float isolated = smoothstep(pc.contrast.x, pc.contrast.y, y_sdr / max(local, 0.01));
    float amount = highlight * highlight * mix(pc.contrast.z, 1.0, isolated);
    float y_target = y_sdr * (1.0 + (pc.ui.z - 1.0) * amount);
    vec3 expanded = sdr * (y_target / max(y_sdr, 1e-4));

    // a cena HDR, quando corresponde: luz acima do SDR volta, com a cor da cena nos realces fortes
    if (aligned && info.g > 0.5) {
        vec3 scene = texelFetch(scene_image, p, 0).rgb;
        scene = Finite(scene) ? max(scene, vec3(0.0)) * exp2(info.r) : vec3(0.0);
        float y_scene = Luma(scene);
        float scene_weight = smoothstep(0.15, 0.6, m_sdr);
        if (y_scene * scene_weight > Luma(expanded)) {
            float y_new = mix(Luma(expanded), y_scene, scene_weight);
            float gain = y_new / max(y_sdr, 1e-4);
            float restore = pc.knee.z * highlight * clamp((gain - 1.0) * 0.5, 0.0, 1.0);
            expanded = mix(expanded * (y_new / max(Luma(expanded), 1e-4)), scene * (y_new / max(y_scene, 1e-4)), restore);
        }
    }

    float diff = Max3(abs(final_gamma - sdr_gamma));
    float visible = 1.0 - smoothstep(pc.ui.x, pc.ui.y, diff);
    result = vec4((expanded - sdr) * visible, visible);
}
