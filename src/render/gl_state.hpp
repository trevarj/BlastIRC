#pragma once

#include <GLES2/gl2.h>

namespace blast::render_detail {
inline constexpr const char *vertex = R"glsl(
precision highp float;
attribute vec2 a_position;
uniform mat3 Transform;
uniform vec2 Surface, Extent;
varying vec2 uv;
void main() {
    uv = a_position;
    vec3 p = Transform * vec3(a_position * Extent, 1.0);
    gl_Position = vec4(p.x / Surface.x * 2.0 - 1.0, 1.0 - p.y / Surface.y * 2.0, 0.0, 1.0);
}
)glsl";

// Custom draws share a GLES context with the native renderer. Restore every state we change.
struct GlState {
    GLint program{}, framebuffer{}, viewport[4]{}, scissor[4]{}, buffer{}, activeTexture{},
        texture{};
    GLint srcRgb{}, dstRgb{}, srcAlpha{}, dstAlpha{}, eqRgb{}, eqAlpha{};
    GLint attribute{}, attributeSize{}, attributeType{}, attributeNormalized{}, attributeStride{},
        attributeBuffer{};
    void *attributePointer = nullptr;
    GLboolean blend{}, scissorEnabled{};
    GLint secondTexture = -1;
    explicit GlState(bool twoTextures = false) {
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &framebuffer);
        glGetIntegerv(GL_VIEWPORT, viewport);
        glGetIntegerv(GL_SCISSOR_BOX, scissor);
        glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &buffer);
        glGetIntegerv(GL_ACTIVE_TEXTURE, &activeTexture);
        if (twoTextures) {
            glActiveTexture(GL_TEXTURE1);
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &secondTexture);
        }
        glActiveTexture(GL_TEXTURE0);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
        glGetIntegerv(GL_BLEND_SRC_RGB, &srcRgb);
        glGetIntegerv(GL_BLEND_DST_RGB, &dstRgb);
        glGetIntegerv(GL_BLEND_SRC_ALPHA, &srcAlpha);
        glGetIntegerv(GL_BLEND_DST_ALPHA, &dstAlpha);
        glGetIntegerv(GL_BLEND_EQUATION_RGB, &eqRgb);
        glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &eqAlpha);
        blend = glIsEnabled(GL_BLEND);
        scissorEnabled = glIsEnabled(GL_SCISSOR_TEST);
        glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &attribute);
        glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_SIZE, &attributeSize);
        glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_TYPE, &attributeType);
        glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED, &attributeNormalized);
        glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &attributeStride);
        glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &attributeBuffer);
        glGetVertexAttribPointerv(0, GL_VERTEX_ATTRIB_ARRAY_POINTER, &attributePointer);
    }
    ~GlState() {
        restoreTarget();
        glUseProgram(program);
        glBindBuffer(GL_ARRAY_BUFFER, attributeBuffer);
        glVertexAttribPointer(0, attributeSize, attributeType, attributeNormalized, attributeStride,
                              attributePointer);
        if (attribute)
            glEnableVertexAttribArray(0);
        else
            glDisableVertexAttribArray(0);
        glBindBuffer(GL_ARRAY_BUFFER, buffer);
        if (secondTexture != -1) {
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, secondTexture);
        }
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, texture);
        glActiveTexture(activeTexture);
        glBlendFuncSeparate(srcRgb, dstRgb, srcAlpha, dstAlpha);
        glBlendEquationSeparate(eqRgb, eqAlpha);
        if (blend)
            glEnable(GL_BLEND);
        else
            glDisable(GL_BLEND);
    }
    void restoreTarget() const {
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
        glScissor(scissor[0], scissor[1], scissor[2], scissor[3]);
        if (scissorEnabled)
            glEnable(GL_SCISSOR_TEST);
        else
            glDisable(GL_SCISSOR_TEST);
    }
};
} // namespace blast::render_detail
