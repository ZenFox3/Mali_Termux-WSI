#version 450
/* white: the blend constants supply the clear color */
layout(location = 0) out vec4 c[4];
void main() { for (int i = 0; i < 4; i++) c[i] = vec4(1.0); }
