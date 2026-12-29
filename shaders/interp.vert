#version 460
// 全屏三角形，不需要顶点缓冲
void main() {
  vec2 pos = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
  gl_Position = vec4(pos * 2.0 - 1.0, 0.0, 1.0);
}
