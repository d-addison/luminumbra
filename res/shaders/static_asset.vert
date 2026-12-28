#version 450 core
layout(location = 0) in vec3 a_position;
layout(location = 1) in vec3 a_normal;
layout(location = 2) in vec2 a_uv;
layout(location = 3) in vec4 a_wear;
layout(location = 4) in vec4 a_wind; // normalized trunk, branch, flutter, phase
uniform mat4 u_model;
uniform mat4 u_previousModel;
uniform bool u_hasPreviousModel;
uniform mat3 u_normal;
uniform mat4 u_view;
uniform mat4 u_projection;
uniform bool u_hasWind = false;
uniform float u_time = 0.0;
uniform float u_prevTime = 0.0;
uniform float u_windStrength = 0.0;
out vec3 worldPosition;
out vec3 previousWorldPosition; // Swayed at u_prevTime, for motion vectors.
out vec3 worldNormal;
out vec3 viewPosition;
out vec2 rawUv;
out vec4 wearData;
// The authored branch of windSway() in instanced_mesh.vert.
vec3 windSway(vec3 base, vec2 origin, float t) {
    if (!u_hasWind || u_windStrength <= 0.0) return base;
    float gust = dot(origin, vec2(0.15, 0.13));
    float branch = gust + a_wind.a * 6.28318530718;
    float bend = 0.060 * a_wind.r * sin(t * 1.3 + gust);
    float sway = 0.018 * a_wind.g * sin(t * 2.7 + branch);
    float flutter = 0.007 * a_wind.b * sin(t * 10.1 + branch);
    base.xz += vec2(1.0, 0.6) * ((bend + sway + flutter) * u_windStrength);
    return base;
}
void main() {
    vec4 world = u_model * vec4(a_position, 1.0);
    if (u_hasPreviousModel) {
        vec4 prior = u_previousModel * vec4(a_position, 1.0);
        previousWorldPosition = windSway(prior.xyz, u_previousModel[3].xz, u_prevTime);
    } else {
        previousWorldPosition = windSway(world.xyz, u_model[3].xz, u_prevTime);
    }
    world.xyz = windSway(world.xyz, u_model[3].xz, u_time);
    worldPosition = world.xyz;
    worldNormal = normalize(u_normal * a_normal);
    vec4 view = u_view * world;
    viewPosition = view.xyz;
    rawUv = a_uv;
    wearData = a_wear;
    gl_Position = u_projection * view;
}
