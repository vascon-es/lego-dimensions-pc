#version 450
// HDR nativo, passo 2 de 3: um texel (1x1). Junta a grade de hdr_exposure.frag:
//   r: log2 da escala cena -> SDR, suavizada no tempo (a exposicao do jogo muda aos poucos; sem isso o brilho dos
//      realces tremeria de um quadro para o outro). So muda nos quadros em que a cena corresponde a imagem.
//   g: a escala ja vale (houve um quadro com tons medios suficientes)
//   b: 1 = a cena HDR corresponde pixel a pixel a imagem SDR (a malha de distorcao do jogo esta parada)
//   a: peso dos tons medios deste quadro (diagnostico)

layout(set = 0, binding = 0) uniform sampler2D stats;    // grade
layout(set = 0, binding = 1) uniform sampler2D previous; // resultado do quadro anterior
layout(push_constant) uniform Constants {
    vec4 grid;   // largura, altura da grade, peso do quadro novo (0..1), peso minimo
    vec4 warp;   // diferenca (gama) abaixo da qual o bloco esta parado, fracao de blocos parados para valer, -, -
    vec4 unused1, unused2;
} pc;

layout(location = 0) out vec4 result;

void main() {
    float sum = 0.0, weight = 0.0, still = 0.0;
    for (int y = 0; y < int(pc.grid.y); ++y) {
        for (int x = 0; x < int(pc.grid.x); ++x) {
            vec4 s = texelFetch(stats, ivec2(x, y), 0);
            sum += s.r * s.g;
            weight += s.g;
            still += s.a < pc.warp.x ? 1.0 : 0.0; // (as faixas de cinema mudam alguns blocos; a ampliacao, quase todos)
        }
    }
    float aligned = still >= pc.warp.y * pc.grid.x * pc.grid.y ? 1.0 : 0.0;
    vec4 before = texelFetch(previous, ivec2(0), 0);
    float scale = before.r, valid = before.g;
    if (aligned > 0.5 && weight >= pc.grid.w) {
        float current = sum / weight;
        scale = valid > 0.5 ? mix(before.r, current, pc.grid.z) : current;
        valid = 1.0;
    }
    result = vec4(scale, valid, aligned, weight);
}
