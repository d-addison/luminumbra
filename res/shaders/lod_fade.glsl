// Both submissions evaluate the same integer Bayer rank in framebuffer space.
// Coarse owns ranks below the cut, fine owns the rest. Zero means a single draw.
uniform int u_lodFade = 0;

bool lodMasked() {
    if (u_lodFade == 0) return false;
    ivec2 p = ivec2(gl_FragCoord.xy);
    int rank = ((p.x ^ p.y) & 1) * 8 + (p.y & 1) * 4
             + ((p.x ^ p.y) & 2) + ((p.y >> 1) & 1);
    bool coarse = rank < 2 * abs(u_lodFade);
    return coarse != (u_lodFade > 0);
}
