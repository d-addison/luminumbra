#version 450 core
out float FragColor;

in vec2 TexCoords;
uniform bool u_fastFilter = false;

uniform sampler2D u_ssaoInput;

void main() 
{
    vec2 texelSize = 1.0 / vec2(textureSize(u_ssaoInput, 0));
    float result = 0.0;
    if (u_fastFilter) {
        // Nine gathers cover the same 25 nearest texels, including repeat at
        // the edges. Keep the original column-major accumulation order.
        for (int x = -2; x <= 2; x += 2) {
            vec2 uv = TexCoords + vec2(float(x) + 0.5, -1.5) * texelSize;
            vec4 a = textureGather(u_ssaoInput, uv);
            vec4 b = textureGather(u_ssaoInput, uv + vec2(0.0, 2.0 * texelSize.y));
            vec4 c = textureGather(u_ssaoInput, uv + vec2(0.0, 4.0 * texelSize.y));
            result += a.w;
            result += a.x;
            result += b.w;
            result += b.x;
            result += c.w;
            if (x < 2) {
                result += a.z;
                result += a.y;
                result += b.z;
                result += b.y;
                result += c.z;
            }
        }
        FragColor = result / 25.0;
        return;
    }
    for (int x = -2; x <= 2; ++x) 
    {
        for (int y = -2; y <= 2; ++y) 
        {
            vec2 offset = vec2(float(x), float(y)) * texelSize;
            result += texture(u_ssaoInput, TexCoords + offset).r;
        }
    }
    FragColor = result / (5.0 * 5.0);
}