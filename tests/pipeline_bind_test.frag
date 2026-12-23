#version 450
layout(location = 0) out vec4 color;
layout(push_constant) uniform Params { vec4 value; } pc;
layout(constant_id = 0) const uint swap_channels = 0;
void main() {
    color = swap_channels != 0 ? pc.value.bgra : pc.value;
}
