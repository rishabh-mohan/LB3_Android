#version 450

layout(constant_id = 1227) const uint s_transform = 0u;

layout(location = 0) out vec2 o_coord;

void main() {
  vec2 coord = vec2(
    float(gl_VertexIndex & 2),
    float(gl_VertexIndex & 1) * 2.0f);

  o_coord = coord;
  vec2 pos = -1.0f + 2.0f * coord;
  if (s_transform == 1u) {
    pos = vec2(-pos.y, pos.x);
  } else if (s_transform == 2u) {
    pos = vec2(-pos.x, -pos.y);
  } else if (s_transform == 3u) {
    pos = vec2(pos.y, -pos.x);
  }
  gl_Position = vec4(pos, 0.0f, 1.0f);
}
