// HDR nativo: funcoes comuns das passagens hdr_*.frag (saida HDR10 / scRGB).
// Convencao: cor linear em BT.709 em que 1.0 = branco do SDR (o "paper white" escolhido no menu).

const vec3 kLuma709 = vec3(0.2126, 0.7152, 0.0722);

float Luma(vec3 c) {
    return dot(c, kLuma709);
}

float Max3(vec3 c) {
    return max(c.r, max(c.g, c.b));
}

// O buffer de video do jogo e gama 2.2 (feito para um monitor SDR comum), nao a curva sRGB por partes:
// decodificar com 2.2 mantem as sombras como o jogo mostra no SDR.
vec3 DecodeSdr(vec3 c) {
    return pow(clamp(c, 0.0, 1.0), vec3(2.2));
}

vec3 Bt709ToBt2020(vec3 c) {
    const mat3 m = mat3(0.6274040, 0.0690970, 0.0163916,
                        0.3292820, 0.9195400, 0.0880132,
                        0.0433136, 0.0113612, 0.8955950);
    return m * c;
}

// SMPTE ST 2084 (PQ): nits absolutos -> sinal 0..1
vec3 PqEncode(vec3 nits) {
    const float m1 = 0.1593017578125, m2 = 78.84375;
    const float c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    vec3 y = pow(clamp(nits / 10000.0, 0.0, 1.0), vec3(m1));
    return pow((c1 + c2 * y) / (1.0 + c3 * y), vec3(m2));
}

bool Finite(vec3 c) {
    return !any(isnan(c)) && !any(isinf(c));
}
