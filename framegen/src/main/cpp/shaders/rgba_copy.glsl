// 原画 1:1 快速直拷：源图与目标图同尺寸、同格式时跳过 EASU + RCAS 两趟 pass。

layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;

layout(set = 0, binding = 0) uniform sampler2D uSrc;
layout(set = 0, binding = 1, COPY_OUTPUT_FORMAT) uniform writeonly image2D uDst;

void main() {
    const ivec2 pos = ivec2(gl_GlobalInvocationID.xy);
    const ivec2 size = imageSize(uDst);
    if (pos.x >= size.x || pos.y >= size.y) {
        return;
    }
    imageStore(uDst, pos, texelFetch(uSrc, pos, 0));
}
