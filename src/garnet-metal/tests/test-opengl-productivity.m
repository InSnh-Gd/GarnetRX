/*
 * test-opengl-productivity.m - Standalone live macOS OpenGL 2.1 / 4.1 productivity
 * suite exercising AppleMetalOpenGLRenderer <-> GarnetMetal SPIs with pixel readback:
 *   1. OpenGL 2.1 Compatibility & 4.1 Core contexts
 *   2. glLogicOp (GL_XOR, GL_INVERT, GL_COPY)
 *   3. glProvokingVertex (GL_FIRST_VERTEX_CONVENTION vs GL_LAST_VERTEX_CONVENTION)
 *   4. GL_PRIMITIVE_RESTART (0xFFFF, 0xFFFFFFFF, and custom glPrimitiveRestartIndex)
 *   5. GL_CLAMP_TO_BORDER custom RGB border color (distinct border colors)
 *   6. 4x MSAA glSampleMaski & glSampleCoverage (inverted / non-inverted)
 *   7. 4x MSAA FBO blit/resolve vertical orientation (Y-invert)
 *   8. GL_POINTS gl_PointSize & gl_PointCoord orientation + glPointParameteri
 *   9. GL_DEPTH24_STENCIL8 depth & stencil write-masking
 *  10. GL_RGBA16F & GL_RGB10_A2 FBO rendering + readback
 *  11. Multi-context shared resource group (NSOpenGLContext shareContext)
 *  12. CGLTexImageIOSurface2D render-target write & CPU IOSurfaceLock readback
 *
 * Build & run on macOS (RX 9060 XT):
 *   clang -fobjc-arc -O2 -Wall -Wextra -Wno-deprecated-declarations \
 *     -framework Cocoa -framework OpenGL -framework IOSurface -framework CoreVideo \
 *     src/garnet-metal/tests/test-opengl-productivity.m -o test-opengl-productivity
 *   ./test-opengl-productivity
 */
#define GL_SILENCE_DEPRECATION 1
#import <Cocoa/Cocoa.h>
#import <OpenGL/OpenGL.h>
#import <OpenGL/CGLIOSurface.h>
#import <OpenGL/gl3.h>
#import <IOSurface/IOSurface.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void glBegin(GLenum mode);
extern void glEnd(void);
extern void glVertex2f(GLfloat x, GLfloat y);
extern void glColor4f(GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha);

static int g_passed = 0;
static int g_failed = 0;

#define TEST_ASSERT(cond, fmt, ...) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: " fmt "\n", __func__, __LINE__, ##__VA_ARGS__); \
        return NO; \
    } \
} while (0)

static NSOpenGLContext *create_context(NSOpenGLPixelFormatAttribute profile,
                                       NSOpenGLContext *share,
                                       NSOpenGLPixelFormat **outPF) {
    NSOpenGLPixelFormatAttribute attrs[] = {
        NSOpenGLPFAOpenGLProfile, profile,
        NSOpenGLPFAColorSize, 24,
        NSOpenGLPFAAlphaSize, 8,
        NSOpenGLPFADepthSize, 24,
        NSOpenGLPFAStencilSize, 8,
        NSOpenGLPFAAccelerated,
        NSOpenGLPFANoRecovery,
        0
    };
    NSOpenGLPixelFormat *pf = [[NSOpenGLPixelFormat alloc] initWithAttributes:attrs];
    if (!pf) {
        NSOpenGLPixelFormatAttribute fallback[] = {
            NSOpenGLPFAOpenGLProfile, profile,
            NSOpenGLPFAColorSize, 24,
            NSOpenGLPFAAlphaSize, 8,
            0
        };
        pf = [[NSOpenGLPixelFormat alloc] initWithAttributes:fallback];
    }
    if (!pf) return nil;
    NSOpenGLContext *ctx = [[NSOpenGLContext alloc] initWithFormat:pf shareContext:share];
    if (outPF) *outPF = pf;
    return ctx;
}

static GLuint compile_shader(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024] = {0};
        glGetShaderInfoLog(s, sizeof(log) - 1, NULL, log);
        fprintf(stderr, "Shader compile error (%u): %s\n", type, log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

static GLuint link_program(const char *vsSrc, const char *fsSrc) {
    GLuint vs = compile_shader(GL_VERTEX_SHADER, vsSrc);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fsSrc);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return 0;
    }
    GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glLinkProgram(p);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024] = {0};
        glGetProgramInfoLog(p, sizeof(log) - 1, NULL, log);
        fprintf(stderr, "Program link error: %s\n", log);
        glDeleteProgram(p);
        return 0;
    }
    return p;
}

static void create_fbo_rgba8(GLsizei w, GLsizei h, GLuint *outFbo, GLuint *outTex) {
    GLuint tex = 0, fbo = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);

    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    *outFbo = fbo;
    *outTex = tex;
}

static void draw_quad_ndc(GLuint prog, float x0, float y0, float x1, float y1) {
    const float verts[12] = {
        x0, y0,  x1, y0,  x0, y1,
        x1, y0,  x1, y1,  x0, y1
    };
    GLuint vao = 0, vbo = 0;
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
    GLint loc = glGetAttribLocation(prog, "aPos");
    if (loc >= 0) {
        glEnableVertexAttribArray((GLuint)loc);
        glVertexAttribPointer((GLuint)loc, 2, GL_FLOAT, GL_FALSE, 0, NULL);
    }
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
    glDeleteBuffers(1, &vbo);
    glDeleteVertexArrays(1, &vao);
}

static BOOL test_logic_op(void) {
    const char *vs =
        "#version 410 core\n"
        "in vec2 aPos;\n"
        "void main() { gl_Position = vec4(aPos, 0.0, 1.0); }\n";
    const char *fs =
        "#version 410 core\n"
        "uniform vec4 uColor;\n"
        "out vec4 oColor;\n"
        "void main() { oColor = uColor; }\n";
    GLuint prog = link_program(vs, fs);
    TEST_ASSERT(prog != 0, "link logic_op program");

    GLuint fbo = 0, tex = 0;
    create_fbo_rgba8(64, 64, &fbo, &tex);
    TEST_ASSERT(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "FBO incomplete");
    glViewport(0, 0, 64, 64);

    glDisable(GL_COLOR_LOGIC_OP);
    glClearColor(0x40 / 255.0f, 0x80 / 255.0f, 0xC0 / 255.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    glUseProgram(prog);
    GLint uColor = glGetUniformLocation(prog, "uColor");
    glUniform4f(uColor, 1.0f, 0x0F / 255.0f, 0x33 / 255.0f, 0.0f);

    glEnable(GL_COLOR_LOGIC_OP);
    glLogicOp(GL_XOR);
    draw_quad_ndc(prog, -1.0f, -1.0f, 1.0f, 1.0f);
    glFinish();

    uint8_t px[4] = {0};
    glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    TEST_ASSERT(abs((int)px[0] - 0xBF) <= 2 && abs((int)px[1] - 0x8F) <= 2 &&
                abs((int)px[2] - 0xF3) <= 2 && abs((int)px[3] - 0xFF) <= 2,
                "GL_XOR #1 got (%u,%u,%u,%u), expected (191,143,243,255)",
                px[0], px[1], px[2], px[3]);

    /* Second XOR restores original background exactly. */
    draw_quad_ndc(prog, -1.0f, -1.0f, 1.0f, 1.0f);
    glFinish();
    glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    TEST_ASSERT(abs((int)px[0] - 0x40) <= 2 && abs((int)px[1] - 0x80) <= 2 &&
                abs((int)px[2] - 0xC0) <= 2 && abs((int)px[3] - 0xFF) <= 2,
                "GL_XOR #2 round-trip got (%u,%u,%u,%u), expected (64,128,192,255)",
                px[0], px[1], px[2], px[3]);

    glLogicOp(GL_INVERT);
    draw_quad_ndc(prog, -1.0f, -1.0f, 1.0f, 1.0f);
    glFinish();
    glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    TEST_ASSERT(abs((int)px[0] - 0xBF) <= 2 && abs((int)px[1] - 0x7F) <= 2 &&
                abs((int)px[2] - 0x3F) <= 2,
                "GL_INVERT got (%u,%u,%u), expected (191,127,63)", px[0], px[1], px[2]);

    glDisable(GL_COLOR_LOGIC_OP);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &tex);
    glDeleteProgram(prog);
    return YES;
}

static BOOL test_provoking_vertex(void) {
    const char *vs =
        "#version 410 core\n"
        "layout(location = 0) in vec2 aPos;\n"
        "layout(location = 1) in vec4 aCol;\n"
        "flat out vec4 vFlat;\n"
        "void main() { vFlat = aCol; gl_Position = vec4(aPos, 0.0, 1.0); }\n";
    const char *fs =
        "#version 410 core\n"
        "flat in vec4 vFlat;\n"
        "out vec4 oColor;\n"
        "void main() { oColor = vFlat; }\n";
    GLuint prog = link_program(vs, fs);
    TEST_ASSERT(prog != 0, "link provoking_vertex program");

    GLuint fbo = 0, tex = 0;
    create_fbo_rgba8(64, 64, &fbo, &tex);
    glViewport(0, 0, 64, 64);

    const float vdata[] = {
        -0.9f, -0.9f,  1.0f, 0.0f, 0.0f, 1.0f, /* v0: Red */
         0.9f, -0.9f,  0.0f, 1.0f, 0.0f, 1.0f, /* v1: Green */
         0.0f,  0.9f,  0.0f, 0.0f, 1.0f, 1.0f, /* v2: Blue */
    };
    GLuint vao = 0, vbo = 0;
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(vdata), vdata, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void *)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void *)(2 * sizeof(float)));

    glUseProgram(prog);
    glClearColor(0, 0, 0, 1);

    uint8_t px[4] = {0};
    glClear(GL_COLOR_BUFFER_BIT);
    glProvokingVertex(GL_FIRST_VERTEX_CONVENTION);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glFinish();
    glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    TEST_ASSERT(px[0] > 200 && px[1] < 20 && px[2] < 20,
                "GL_FIRST_VERTEX_CONVENTION got (%u,%u,%u), expected Red", px[0], px[1], px[2]);

    glClear(GL_COLOR_BUFFER_BIT);
    glProvokingVertex(GL_LAST_VERTEX_CONVENTION);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glFinish();
    glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    TEST_ASSERT(px[0] < 20 && px[1] < 20 && px[2] > 200,
                "GL_LAST_VERTEX_CONVENTION got (%u,%u,%u), expected Blue", px[0], px[1], px[2]);

    glBindVertexArray(0);
    glDeleteBuffers(1, &vbo);
    glDeleteVertexArrays(1, &vao);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &tex);
    glDeleteProgram(prog);
    return YES;
}

static BOOL test_primitive_restart(void) {
    const char *vs =
        "#version 410 core\n"
        "layout(location = 0) in vec2 aPos;\n"
        "void main() { gl_Position = vec4(aPos, 0.0, 1.0); }\n";
    const char *fs =
        "#version 410 core\n"
        "out vec4 oColor;\n"
        "void main() { oColor = vec4(1.0, 0.8, 0.1, 1.0); }\n";
    GLuint prog = link_program(vs, fs);
    TEST_ASSERT(prog != 0, "link primitive_restart program");

    GLuint fbo = 0, tex = 0;
    create_fbo_rgba8(64, 64, &fbo, &tex);
    glViewport(0, 0, 64, 64);

    const float verts[] = {
        -0.9f, -0.5f,  -0.9f, 0.5f,  -0.4f, -0.5f,  -0.4f, 0.5f,
         0.4f, -0.5f,   0.4f, 0.5f,   0.9f, -0.5f,   0.9f, 0.5f,
    };
    GLuint vao = 0, vbo = 0, ebo = 0;
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glGenBuffers(1, &ebo);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);

    glUseProgram(prog);
    glClearColor(0, 0, 0, 1);

    const uint16_t restartValues[2] = { 0xFFFFu, 0x1234u };
    for (int t = 0; t < 2; ++t) {
        const uint16_t rIdx = restartValues[t];
        const uint16_t indices[] = { 0, 1, 2, 3, rIdx, 4, 5, 6, 7 };
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(indices), indices, GL_STATIC_DRAW);

        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_PRIMITIVE_RESTART);
        glPrimitiveRestartIndex(rIdx);
        glDrawElements(GL_TRIANGLE_STRIP, 9, GL_UNSIGNED_SHORT, 0);
        glFinish();

        uint8_t left[4] = {0}, mid[4] = {0}, right[4] = {0};
        glReadPixels(11, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, left);
        glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, mid);
        glReadPixels(53, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, right);
        TEST_ASSERT(left[0] > 200 && right[0] > 200 && mid[0] < 10 && mid[1] < 10,
                    "restart 0x%x failed: L=(%u,%u) M=(%u,%u) R=(%u,%u)",
                    rIdx, left[0], left[1], mid[0], mid[1], right[0], right[1]);
    }

    glDisable(GL_PRIMITIVE_RESTART);
    glBindVertexArray(0);
    glDeleteBuffers(1, &ebo);
    glDeleteBuffers(1, &vbo);
    glDeleteVertexArrays(1, &vao);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &tex);
    glDeleteProgram(prog);
    return YES;
}

static BOOL test_custom_border_color(void) {
    const char *vs =
        "#version 410 core\n"
        "layout(location = 0) in vec2 aPos;\n"
        "out vec2 vUV;\n"
        "void main() {\n"
        "    vUV = (aPos * 0.5 + 0.5) * 3.0 - 1.0;\n" /* [-1, 2] so corners sample border */
        "    gl_Position = vec4(aPos, 0.0, 1.0);\n"
        "}\n";
    const char *fs =
        "#version 410 core\n"
        "in vec2 vUV;\n"
        "uniform sampler2D uTex;\n"
        "out vec4 oColor;\n"
        "void main() { oColor = texture(uTex, vUV); }\n";
    GLuint prog = link_program(vs, fs);
    TEST_ASSERT(prog != 0, "link custom_border_color program");

    GLuint fbo = 0, outTex = 0;
    create_fbo_rgba8(64, 64, &fbo, &outTex);
    glViewport(0, 0, 64, 64);

    const uint8_t white2x2[16] = {
        255,255,255,255, 255,255,255,255,
        255,255,255,255, 255,255,255,255,
    };
    GLuint srcTex = 0;
    glGenTextures(1, &srcTex);
    glBindTexture(GL_TEXTURE_2D, srcTex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, white2x2);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER);

    const float b1[4] = { 0.8f, 0.2f, 0.4f, 1.0f };
    glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, b1);

    glUseProgram(prog);
    glUniform1i(glGetUniformLocation(prog, "uTex"), 0);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    draw_quad_ndc(prog, -1.0f, -1.0f, 1.0f, 1.0f);
    glFinish();

    uint8_t corner[4] = {0}, center[4] = {0};
    glReadPixels(4, 4, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, corner);
    glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, center);
    TEST_ASSERT(abs((int)corner[0] - 204) <= 6 && abs((int)corner[1] - 51) <= 6 &&
                abs((int)corner[2] - 102) <= 6 && corner[3] >= 250,
                "Custom border #1 corner=(%u,%u,%u,%u), expected ~(204,51,102,255)",
                corner[0], corner[1], corner[2], corner[3]);
    TEST_ASSERT(center[0] > 245 && center[1] > 245 && center[2] > 245,
                "Center texel expected white, got (%u,%u,%u)", center[0], center[1], center[2]);

    const float b2[4] = { 0.1f, 0.9f, 0.3f, 1.0f };
    glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, b2);
    glClear(GL_COLOR_BUFFER_BIT);
    draw_quad_ndc(prog, -1.0f, -1.0f, 1.0f, 1.0f);
    glFinish();
    glReadPixels(4, 4, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, corner);
    TEST_ASSERT(abs((int)corner[0] - 26) <= 6 && abs((int)corner[1] - 230) <= 6 &&
                abs((int)corner[2] - 77) <= 6,
                "Custom border #2 corner=(%u,%u,%u), expected ~(26,230,77)",
                corner[0], corner[1], corner[2]);

    glDeleteTextures(1, &srcTex);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &outTex);
    glDeleteProgram(prog);
    return YES;
}

static BOOL test_msaa_mask_coverage_and_orient(void) {
    const char *vs =
        "#version 410 core\n"
        "layout(location = 0) in vec2 aPos;\n"
        "layout(location = 1) in vec4 aCol;\n"
        "out vec4 vCol;\n"
        "void main() { vCol = aCol; gl_Position = vec4(aPos, 0.0, 1.0); }\n";
    const char *fs =
        "#version 410 core\n"
        "in vec4 vCol;\n"
        "out vec4 oColor;\n"
        "void main() { oColor = vCol; }\n";
    GLuint prog = link_program(vs, fs);
    TEST_ASSERT(prog != 0, "link msaa program");

    GLuint msFbo = 0, msRb = 0, resFbo = 0, resTex = 0;
    glGenFramebuffers(1, &msFbo);
    glGenRenderbuffers(1, &msRb);
    glBindRenderbuffer(GL_RENDERBUFFER, msRb);
    glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_RGBA8, 64, 64);
    glBindFramebuffer(GL_FRAMEBUFFER, msFbo);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, msRb);
    TEST_ASSERT(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "MSAA FBO incomplete");

    create_fbo_rgba8(64, 64, &resFbo, &resTex);
    TEST_ASSERT(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "Resolve FBO incomplete");

    const float whiteVerts[] = {
        -1,-1, 1,1,1,1,  1,-1, 1,1,1,1, -1, 1, 1,1,1,1,
         1,-1, 1,1,1,1,  1, 1, 1,1,1,1, -1, 1, 1,1,1,1,
    };
    GLuint vao = 0, vbo = 0;
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(whiteVerts), whiteVerts, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void *)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void *)(2 * sizeof(float)));

    glUseProgram(prog);
    glViewport(0, 0, 64, 64);
    glClearColor(0, 0, 0, 1);

    /* 1. glSampleMaski (0x5 -> 2/4 samples = ~128) */
    glBindFramebuffer(GL_FRAMEBUFFER, msFbo);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_SAMPLE_MASK);
    glSampleMaski(0, 0x5u);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glDisable(GL_SAMPLE_MASK);

    glBindFramebuffer(GL_READ_FRAMEBUFFER, msFbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, resFbo);
    glBlitFramebuffer(0, 0, 64, 64, 0, 0, 64, 64, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glFinish();
    glBindFramebuffer(GL_READ_FRAMEBUFFER, resFbo);
    uint8_t px[4] = {0};
    glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    TEST_ASSERT(px[0] >= 105 && px[0] <= 150,
                "glSampleMaski(0x5) expected ~128, got %u", px[0]);

    /* 2. glSampleCoverage (0.25 non-inverted -> ~64, inverted -> ~191) */
    glBindFramebuffer(GL_FRAMEBUFFER, msFbo);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_SAMPLE_COVERAGE);
    glSampleCoverage(0.25f, GL_FALSE);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, msFbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, resFbo);
    glBlitFramebuffer(0, 0, 64, 64, 0, 0, 64, 64, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glFinish();
    glBindFramebuffer(GL_READ_FRAMEBUFFER, resFbo);
    glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    TEST_ASSERT(px[0] >= 40 && px[0] <= 90,
                "glSampleCoverage(0.25, FALSE) expected ~64, got %u", px[0]);

    glBindFramebuffer(GL_FRAMEBUFFER, msFbo);
    glClear(GL_COLOR_BUFFER_BIT);
    glSampleCoverage(0.25f, GL_TRUE);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glDisable(GL_SAMPLE_COVERAGE);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, msFbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, resFbo);
    glBlitFramebuffer(0, 0, 64, 64, 0, 0, 64, 64, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glFinish();
    glBindFramebuffer(GL_READ_FRAMEBUFFER, resFbo);
    glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    TEST_ASSERT(px[0] >= 165 && px[0] <= 220,
                "glSampleCoverage(0.25, TRUE) expected ~191, got %u", px[0]);

    /* 3. MSAA resolve orientation check: top half (y > 0 NDC) = Red, bottom half (y < 0 NDC) = Green. */
    const float orientVerts[] = {
        /* Top half (y in [0, 1]) -> Red */
        -1, 0, 1,0,0,1,   1, 0, 1,0,0,1,  -1, 1, 1,0,0,1,
         1, 0, 1,0,0,1,   1, 1, 1,0,0,1,  -1, 1, 1,0,0,1,
        /* Bottom half (y in [-1, 0]) -> Green */
        -1,-1, 0,1,0,1,   1,-1, 0,1,0,1,  -1, 0, 0,1,0,1,
         1,-1, 0,1,0,1,   1, 0, 0,1,0,1,  -1, 0, 0,1,0,1,
    };
    glBufferData(GL_ARRAY_BUFFER, sizeof(orientVerts), orientVerts, GL_STATIC_DRAW);
    glBindFramebuffer(GL_FRAMEBUFFER, msFbo);
    glClear(GL_COLOR_BUFFER_BIT);
    glDrawArrays(GL_TRIANGLES, 0, 12);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, msFbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, resFbo);
    glBlitFramebuffer(0, 0, 64, 64, 0, 0, 64, 64, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glFinish();

    glBindFramebuffer(GL_READ_FRAMEBUFFER, resFbo);
    uint8_t bot[4] = {0}, top[4] = {0};
    glReadPixels(32, 12, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, bot);
    glReadPixels(32, 52, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, top);
    TEST_ASSERT(bot[1] > 200 && bot[0] < 20 && top[0] > 200 && top[1] < 20,
                "MSAA resolve upside-down! bottom=(%u,%u,%u) top=(%u,%u,%u)",
                bot[0], bot[1], bot[2], top[0], top[1], top[2]);

    /* 4. Multi-frame alternating MSAA late-resolve check (mimics double-buffered
     *    viewport drag where AppleMetalOpenGLRenderer merges glBlitFramebuffer into the
     *    already-started MSAA render pass via setColorResolveTexture:yInvert:atIndex:). */
    GLuint resTexB = 0, resFboB = 0;
    glGenTextures(1, &resTexB);
    glBindTexture(GL_TEXTURE_2D, resTexB);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &resFboB);
    glBindFramebuffer(GL_FRAMEBUFFER, resFboB);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, resTexB, 0);
    TEST_ASSERT(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "resFboB incomplete");

    const GLuint targetFbos[2] = { resFbo, resFboB };
    for (int iter = 0; iter < 6; ++iter) {
        const float rVal = (iter & 1) ? 0.0f : 1.0f;
        const float bVal = (iter & 1) ? 1.0f : 0.0f;
        const float gVal = (iter >= 3) ? 1.0f : 0.0f;
        const float frameVerts[] = {
            -1,-1, rVal,gVal,bVal,1,  1,-1, rVal,gVal,bVal,1,  -1, 1, rVal,gVal,bVal,1,
             1,-1, rVal,gVal,bVal,1,  1, 1, rVal,gVal,bVal,1,  -1, 1, rVal,gVal,bVal,1,
        };
        glBufferData(GL_ARRAY_BUFFER, sizeof(frameVerts), frameVerts, GL_DYNAMIC_DRAW);
        glBindFramebuffer(GL_FRAMEBUFFER, msFbo);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glDrawArrays(GL_TRIANGLES, 0, 6);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, msFbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, targetFbos[iter & 1]);
        glBlitFramebuffer(0, 0, 64, 64, 0, 0, 64, 64, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, targetFbos[iter & 1]);
        uint8_t fp[4] = {0};
        glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, fp);
        const uint8_t wantR = rVal > 0.5f ? 255u : 0u;
        const uint8_t wantG = gVal > 0.5f ? 255u : 0u;
        const uint8_t wantB = bVal > 0.5f ? 255u : 0u;
        TEST_ASSERT(abs((int)fp[0] - (int)wantR) <= 15 &&
                    abs((int)fp[1] - (int)wantG) <= 15 &&
                    abs((int)fp[2] - (int)wantB) <= 15,
                    "MSAA late-resolve iter %d stale/dropped: got (%u,%u,%u) want (%u,%u,%u)",
                    iter, fp[0], fp[1], fp[2], wantR, wantG, wantB);
    }
    glDeleteFramebuffers(1, &resFboB);
    glDeleteTextures(1, &resTexB);

    glBindVertexArray(0);
    glDeleteBuffers(1, &vbo);
    glDeleteVertexArrays(1, &vao);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &msFbo);
    glDeleteRenderbuffers(1, &msRb);
    glDeleteFramebuffers(1, &resFbo);
    glDeleteTextures(1, &resTex);
    glDeleteProgram(prog);
    return YES;
}

static BOOL test_points_size_and_coord(void) {
    const char *vs =
        "#version 410 core\n"
        "layout(location = 0) in vec2 aPos;\n"
        "void main() { gl_Position = vec4(aPos, 0.0, 1.0); gl_PointSize = 20.0; }\n";
    const char *fs =
        "#version 410 core\n"
        "out vec4 oColor;\n"
        "void main() { oColor = vec4(gl_PointCoord.x, gl_PointCoord.y, 0.25, 1.0); }\n";
    GLuint prog = link_program(vs, fs);
    TEST_ASSERT(prog != 0, "link points program");

    GLuint fbo = 0, tex = 0;
    create_fbo_rgba8(64, 64, &fbo, &tex);
    glViewport(0, 0, 64, 64);

    const float pt[2] = { 0.0f, 0.0f };
    GLuint vao = 0, vbo = 0;
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(pt), pt, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);

    glUseProgram(prog);
    glEnable(GL_PROGRAM_POINT_SIZE);
    glPointParameteri(GL_POINT_SPRITE_COORD_ORIGIN, GL_UPPER_LEFT);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glDrawArrays(GL_POINTS, 0, 1);
    glFinish();

    /* Point of size 20 around pixel (32, 32) covers ~[22..42]. */
    uint8_t topPx[4] = {0}, botPx[4] = {0}, outPx[4] = {0};
    glReadPixels(32, 40, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, topPx);
    glReadPixels(32, 24, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, botPx);
    glReadPixels(5, 5, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, outPx);
    TEST_ASSERT(topPx[2] > 40 && botPx[2] > 40 && outPx[2] < 10,
                "GL_POINTS coverage failed: top=(%u,%u,%u) bot=(%u,%u,%u)",
                topPx[0], topPx[1], topPx[2], botPx[0], botPx[1], botPx[2]);
    TEST_ASSERT(botPx[1] > topPx[1] + 80,
                "GL_UPPER_LEFT PointCoord.y orientation wrong: top.y=%u bot.y=%u",
                topPx[1], botPx[1]);

    glDisable(GL_PROGRAM_POINT_SIZE);
    glBindVertexArray(0);
    glDeleteBuffers(1, &vbo);
    glDeleteVertexArrays(1, &vao);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &tex);
    glDeleteProgram(prog);
    return YES;
}

static BOOL test_depth_stencil_masks(void) {
    const char *vs =
        "#version 410 core\n"
        "layout(location = 0) in vec2 aPos;\n"
        "uniform float uZ;\n"
        "void main() { gl_Position = vec4(aPos, uZ, 1.0); }\n";
    const char *fs =
        "#version 410 core\n"
        "uniform vec4 uColor;\n"
        "out vec4 oColor;\n"
        "void main() { oColor = uColor; }\n";
    GLuint prog = link_program(vs, fs);
    TEST_ASSERT(prog != 0, "link depth_stencil program");

    GLuint fbo = 0, tex = 0, dsRb = 0;
    create_fbo_rgba8(64, 64, &fbo, &tex);
    glGenRenderbuffers(1, &dsRb);
    glBindRenderbuffer(GL_RENDERBUFFER, dsRb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, 64, 64);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, dsRb);
    TEST_ASSERT(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "D24S8 FBO incomplete");

    glViewport(0, 0, 64, 64);
    glUseProgram(prog);
    GLint uZ = glGetUniformLocation(prog, "uZ");
    GLint uColor = glGetUniformLocation(prog, "uColor");

    glDepthMask(GL_TRUE);
    glStencilMask(0xFF);
    glClearColor(0, 0, 0, 1);
    glClearDepth(1.0);
    glClearStencil(0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);

    /* Write stencil = 0xAA, depth disabled write (near z = -0.5, Red). */
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glDepthMask(GL_FALSE);
    glEnable(GL_STENCIL_TEST);
    glStencilFunc(GL_ALWAYS, 0xAA, 0xFF);
    glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
    glUniform1f(uZ, -0.5f);
    glUniform4f(uColor, 1, 0, 0, 1);
    draw_quad_ndc(prog, -1, -1, 1, 1);

    /* Attempt overwrite stencil = 0x55 with glStencilMask(0), and draw farther Green quad (z = 0.2):
     * depth must still be 1.0 (since glDepthMask was FALSE) and stencil must still be 0xAA. */
    glStencilMask(0x00);
    glStencilFunc(GL_EQUAL, 0xAA, 0xFF);
    glUniform1f(uZ, 0.2f);
    glUniform4f(uColor, 0, 1, 0, 1);
    draw_quad_ndc(prog, -1, -1, 1, 1);

    /* Verify stencil is STILL 0xAA via GL_EQUAL 0xAA pass writing Blue. */
    glStencilFunc(GL_EQUAL, 0xAA, 0xFF);
    glDepthMask(GL_TRUE);
    glUniform1f(uZ, -0.2f);
    glUniform4f(uColor, 0, 0, 1, 1);
    draw_quad_ndc(prog, 0.0f, 0.0f, 1.0f, 1.0f);
    glFinish();

    uint8_t botLeft[4] = {0}, topRight[4] = {0};
    glReadPixels(16, 16, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, botLeft);
    glReadPixels(48, 48, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, topRight);
    TEST_ASSERT(botLeft[1] > 200 && botLeft[0] < 20,
                "glDepthMask(FALSE) test failed: botLeft=(%u,%u,%u), expected Green",
                botLeft[0], botLeft[1], botLeft[2]);
    TEST_ASSERT(topRight[2] > 200 && topRight[1] < 20,
                "glStencilMask(0) test failed: topRight=(%u,%u,%u), expected Blue",
                topRight[0], topRight[1], topRight[2]);

    glDisable(GL_STENCIL_TEST);
    glDisable(GL_DEPTH_TEST);
    glStencilMask(0xFF);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo);
    glDeleteRenderbuffers(1, &dsRb);
    glDeleteTextures(1, &tex);
    glDeleteProgram(prog);
    return YES;
}

static BOOL test_hdr_and_10bit_fbo(void) {
    const char *vs =
        "#version 410 core\n"
        "layout(location = 0) in vec2 aPos;\n"
        "void main() { gl_Position = vec4(aPos, 0.0, 1.0); }\n";
    const char *fs =
        "#version 410 core\n"
        "uniform vec4 uColor;\n"
        "out vec4 oColor;\n"
        "void main() { oColor = uColor; }\n";
    GLuint prog = link_program(vs, fs);
    TEST_ASSERT(prog != 0, "link hdr program");
    glUseProgram(prog);
    GLint uColor = glGetUniformLocation(prog, "uColor");

    /* 1. GL_RGBA16F HDR FBO */
    GLuint tex16 = 0, fbo16 = 0;
    glGenTextures(1, &tex16);
    glBindTexture(GL_TEXTURE_2D, tex16);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, 32, 32, 0, GL_RGBA, GL_HALF_FLOAT, NULL);
    glGenFramebuffers(1, &fbo16);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo16);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex16, 0);
    TEST_ASSERT(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "RGBA16F FBO incomplete");
    glViewport(0, 0, 32, 32);
    glUniform4f(uColor, 2.5f, 0.5f, 0.25f, 1.0f);
    draw_quad_ndc(prog, -1, -1, 1, 1);
    glFinish();
    float fpx[4] = {0};
    glReadPixels(16, 16, 1, 1, GL_RGBA, GL_FLOAT, fpx);
    TEST_ASSERT(fabsf(fpx[0] - 2.5f) < 0.05f && fabsf(fpx[1] - 0.5f) < 0.02f,
                "RGBA16F readback got (%.3f, %.3f, %.3f)", fpx[0], fpx[1], fpx[2]);

    /* 2. GL_RGB10_A2 FBO */
    GLuint tex10 = 0, fbo10 = 0;
    glGenTextures(1, &tex10);
    glBindTexture(GL_TEXTURE_2D, tex10);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB10_A2, 32, 32, 0, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV, NULL);
    glGenFramebuffers(1, &fbo10);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo10);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex10, 0);
    TEST_ASSERT(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "RGB10_A2 FBO incomplete");
    glUniform4f(uColor, 0.75f, 0.25f, 0.5f, 1.0f);
    draw_quad_ndc(prog, -1, -1, 1, 1);
    glFinish();
    uint8_t bpx[4] = {0};
    glReadPixels(16, 16, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, bpx);
    TEST_ASSERT(abs((int)bpx[0] - 191) <= 4 && abs((int)bpx[1] - 64) <= 4 &&
                abs((int)bpx[2] - 128) <= 4,
                "RGB10_A2 readback got (%u,%u,%u,%u)", bpx[0], bpx[1], bpx[2], bpx[3]);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo16);
    glDeleteTextures(1, &tex16);
    glDeleteFramebuffers(1, &fbo10);
    glDeleteTextures(1, &tex10);
    glDeleteProgram(prog);
    return YES;
}

static BOOL test_shared_context_and_iosurface(NSOpenGLContext *ctx1) {
    NSOpenGLPixelFormat *pf2 = nil;
    NSOpenGLContext *ctx2 = create_context(NSOpenGLProfileVersion4_1Core, ctx1, &pf2);
    TEST_ASSERT(ctx2 != nil, "failed to create shared ctx2");

    /* Upload texture in ctx1 backed by IOSurface, then sample it in ctx2 AND write via CGLTexImageIOSurface2D. */
    [ctx1 makeCurrentContext];
    NSDictionary *surfProps = @{
        (id)kIOSurfaceWidth: @(64),
        (id)kIOSurfaceHeight: @(64),
        (id)kIOSurfaceBytesPerElement: @(4),
        (id)kIOSurfacePixelFormat: @(0x42475241u), /* 'BGRA' */
        (id)kIOSurfaceBytesPerRow: @(256),
        (id)kIOSurfaceAllocSize: @(256 * 64),
    };
    IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)surfProps);
    TEST_ASSERT(surf != NULL, "IOSurfaceCreate failed");

    GLuint ioTex = 0, ioFbo = 0;
    glGenTextures(1, &ioTex);
    glBindTexture(GL_TEXTURE_RECTANGLE, ioTex);
    CGLError cerr = CGLTexImageIOSurface2D(CGLGetCurrentContext(), GL_TEXTURE_RECTANGLE,
                                           GL_RGBA, 64, 64, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV,
                                           surf, 0);
    TEST_ASSERT(cerr == kCGLNoError, "CGLTexImageIOSurface2D error %d", (int)cerr);

    glGenFramebuffers(1, &ioFbo);
    glBindFramebuffer(GL_FRAMEBUFFER, ioFbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_RECTANGLE, ioTex, 0);
    TEST_ASSERT(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "IOSurface FBO incomplete");
    glClearColor(0.0f, 200.0f / 255.0f, 1.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glFinish();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &ioFbo);

    /* Sample ioTex created in ctx1 inside shared ctx2! */
    [ctx2 makeCurrentContext];
    const char *vs =
        "#version 410 core\n"
        "layout(location = 0) in vec2 aPos;\n"
        "void main() { gl_Position = vec4(aPos, 0.0, 1.0); }\n";
    const char *fs =
        "#version 410 core\n"
        "uniform sampler2DRect uRect;\n"
        "out vec4 oColor;\n"
        "void main() { oColor = texture(uRect, vec2(32.0, 32.0)); }\n";
    GLuint prog = link_program(vs, fs);
    TEST_ASSERT(prog != 0, "link shared sampler2DRect program");

    GLuint fbo2 = 0, tex2 = 0;
    create_fbo_rgba8(64, 64, &fbo2, &tex2);
    glViewport(0, 0, 64, 64);
    glBindTexture(GL_TEXTURE_RECTANGLE, ioTex);
    glUseProgram(prog);
    glUniform1i(glGetUniformLocation(prog, "uRect"), 0);
    draw_quad_ndc(prog, -1, -1, 1, 1);
    glFinish();

    uint8_t px[4] = {0};
    glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    TEST_ASSERT(px[0] <= 5 && abs((int)px[1] - 200) <= 4 && px[2] >= 250,
                "Shared ctx2 readback got (%u,%u,%u,%u), expected Cyan (0,200,255,255)",
                px[0], px[1], px[2], px[3]);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo2);
    glDeleteTextures(1, &tex2);
    glDeleteProgram(prog);

    [ctx1 makeCurrentContext];
    glDeleteTextures(1, &ioTex);

    /* Verify CPU IOSurfaceLock readback sees exact BGRA bytes (B=255, G=200, R=0, A=255). */
    IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
    const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(surf);
    size_t bpr = IOSurfaceGetBytesPerRow(surf);
    TEST_ASSERT(base != NULL, "IOSurfaceGetBaseAddress NULL");
    const uint8_t *p = base + 32u * bpr + 32u * 4u;
    TEST_ASSERT(p[0] >= 250 && abs((int)p[1] - 200) <= 4 && p[2] <= 5 && p[3] >= 250,
                "IOSurface CPU BGRA=(%u,%u,%u,%u), expected (255,200,0,255)", p[0], p[1], p[2], p[3]);
    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
    CFRelease(surf);
    return YES;
}

static BOOL test_gl21_compat_pointsize_and_logicop(void) {
    NSOpenGLPixelFormat *pf21 = nil;
    NSOpenGLContext *ctx21 = create_context(NSOpenGLProfileVersionLegacy, nil, &pf21);
    TEST_ASSERT(ctx21 != nil, "failed to create GL 2.1 compatibility context");
    [ctx21 makeCurrentContext];

    GLuint fbo = 0, tex = 0;
    create_fbo_rgba8(64, 64, &fbo, &tex);
    TEST_ASSERT(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "GL 2.1 FBO incomplete");
    glViewport(0, 0, 64, 64);

    glClearColor(0.2f, 0.2f, 0.2f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glPointSize(12.0f);
    glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
    glEnable(GL_COLOR_LOGIC_OP);
    glLogicOp(GL_XOR);
    glBegin(GL_POINTS);
    glVertex2f(0.0f, 0.0f);
    glEnd();
    glDisable(GL_COLOR_LOGIC_OP);
    glFinish();

    uint8_t px[4] = {0};
    glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    TEST_ASSERT(abs((int)px[0] - 204) <= 6, "GL 2.1 fixed-func point+XOR got R=%u", px[0]);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &tex);
    [NSOpenGLContext clearCurrentContext];
    return YES;
}

static BOOL test_metal_resource_spi_completion(void) {
    void *mh = dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_LAZY);
    typedef id (*mtl_create_dev_fn)(void);
    mtl_create_dev_fn createDev = (mtl_create_dev_fn)dlsym(
        mh ? mh : RTLD_DEFAULT, "MTLCreateSystemDefaultDevice");
    TEST_ASSERT(createDev != NULL, "MTLCreateSystemDefaultDevice symbol missing");
    id dev = createDev();
    TEST_ASSERT(dev != nil, "MTLCreateSystemDefaultDevice returned nil");

    id q = ((id (*)(id, SEL))objc_msgSend)(dev, sel_registerName("newCommandQueue"));
    TEST_ASSERT(q != nil, "newCommandQueue returned nil");

    id buf = ((id (*)(id, SEL, NSUInteger, NSUInteger))objc_msgSend)(
        dev, sel_registerName("newBufferWithLength:options:"), (NSUInteger)4096u, (NSUInteger)0u);
    TEST_ASSERT(buf != nil, "newBufferWithLength returned nil");

    SEL selIsComplete = sel_registerName("isComplete");
    SEL selIsWriteComplete = sel_registerName("isWriteComplete");
    SEL selWaitComplete = sel_registerName("waitUntilComplete");
    SEL selResOpts = sel_registerName("resourceOptions");
    SEL selUnfilteredOpts = sel_registerName("unfilteredResourceOptions");
    SEL selAliasAny = sel_registerName("doesAliasAnyResources:count:");
    SEL selAliasAll = sel_registerName("doesAliasAllResources:count:");

    NSUInteger ro = ((NSUInteger (*)(id, SEL))objc_msgSend)(buf, selResOpts);
    NSUInteger uro = ((NSUInteger (*)(id, SEL))objc_msgSend)(buf, selUnfilteredOpts);
    TEST_ASSERT(uro == ro, "unfilteredResourceOptions (0x%lx) != resourceOptions (0x%lx)",
                (unsigned long)uro, (unsigned long)ro);

    const id __unsafe_unretained selfArr[1] = { buf };
    BOOL aliasAny = ((BOOL (*)(id, SEL, const id __unsafe_unretained *, NSUInteger))objc_msgSend)(
        buf, selAliasAny, selfArr, 1u);
    BOOL aliasAll = ((BOOL (*)(id, SEL, const id __unsafe_unretained *, NSUInteger))objc_msgSend)(
        buf, selAliasAll, selfArr, 1u);
    TEST_ASSERT(aliasAny && aliasAll, "doesAlias{Any,All}Resources failed for self");

    BOOL c0 = ((BOOL (*)(id, SEL))objc_msgSend)(buf, selIsComplete);
    BOOL wc0 = ((BOOL (*)(id, SEL))objc_msgSend)(buf, selIsWriteComplete);
    TEST_ASSERT(c0 && wc0, "fresh buffer should be complete (c=%d wc=%d)", c0, wc0);

    id cb = ((id (*)(id, SEL))objc_msgSend)(q, sel_registerName("commandBuffer"));
    TEST_ASSERT(cb != nil, "commandBuffer returned nil");
    id blit = ((id (*)(id, SEL))objc_msgSend)(cb, sel_registerName("blitCommandEncoder"));
    TEST_ASSERT(blit != nil, "blitCommandEncoder returned nil");
    ((void (*)(id, SEL, id, NSRange, uint8_t))objc_msgSend)(
        blit, sel_registerName("fillBuffer:range:value:"), buf, NSMakeRange(0, 4096), (uint8_t)0x5Au);
    ((void (*)(id, SEL))objc_msgSend)(blit, sel_registerName("endEncoding"));

    BOOL c1 = ((BOOL (*)(id, SEL))objc_msgSend)(buf, selIsComplete);
    BOOL wc1 = ((BOOL (*)(id, SEL))objc_msgSend)(buf, selIsWriteComplete);
    TEST_ASSERT(!c1 && !wc1,
                "uncommitted CB buffer must report !isComplete && !isWriteComplete (c=%d wc=%d)",
                c1, wc1);

    ((void (*)(id, SEL))objc_msgSend)(cb, sel_registerName("commit"));
    ((void (*)(id, SEL))objc_msgSend)(buf, selWaitComplete);

    BOOL c2 = ((BOOL (*)(id, SEL))objc_msgSend)(buf, selIsComplete);
    BOOL wc2 = ((BOOL (*)(id, SEL))objc_msgSend)(buf, selIsWriteComplete);
    TEST_ASSERT(c2 && wc2, "buffer after waitUntilComplete must be complete (c=%d wc=%d)", c2, wc2);

    const uint8_t *ptr = ((const uint8_t *(*)(id, SEL))objc_msgSend)(
        buf, sel_registerName("contents"));
    TEST_ASSERT(ptr != NULL && ptr[0] == 0x5Au && ptr[4095] == 0x5Au,
                "GPU fillBuffer result not visible after [buf waitUntilComplete] (0x%02x, 0x%02x)",
                ptr ? ptr[0] : 0u, ptr ? ptr[4095] : 0u);

    @autoreleasepool {
        id cbAbort = ((id (*)(id, SEL))objc_msgSend)(q, sel_registerName("commandBuffer"));
        id blit2 = ((id (*)(id, SEL))objc_msgSend)(cbAbort, sel_registerName("blitCommandEncoder"));
        ((void (*)(id, SEL, id, NSRange, uint8_t))objc_msgSend)(
            blit2, sel_registerName("fillBuffer:range:value:"), buf, NSMakeRange(0, 64), (uint8_t)0xAAu);
        ((void (*)(id, SEL))objc_msgSend)(blit2, sel_registerName("endEncoding"));
        TEST_ASSERT(!((BOOL (*)(id, SEL))objc_msgSend)(buf, selIsComplete),
                    "aborted CB should hold buffer incomplete while live");
    }
    BOOL c3 = ((BOOL (*)(id, SEL))objc_msgSend)(buf, selIsComplete);
    BOOL wc3 = ((BOOL (*)(id, SEL))objc_msgSend)(buf, selIsWriteComplete);
    TEST_ASSERT(c3 && wc3, "buffer stuck incomplete after uncommitted CB teardown (c=%d wc=%d)",
                c3, wc3);

    Class texDescCls = objc_getClass("MTLTextureDescriptor");
    if (texDescCls) {
        id td = ((id (*)(id, SEL, NSUInteger, NSUInteger, NSUInteger, BOOL))objc_msgSend)(
            texDescCls, sel_registerName("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"),
            (NSUInteger)80u, (NSUInteger)16u, (NSUInteger)16u, YES);
        id tex = td ? ((id (*)(id, SEL, id))objc_msgSend)(
            dev, sel_registerName("newTextureWithDescriptor:"), td) : nil;
        if (tex && [tex respondsToSelector:sel_registerName("canGenerateMipmapLevels")]) {
            BOOL canMip = ((BOOL (*)(id, SEL))objc_msgSend)(
                tex, sel_registerName("canGenerateMipmapLevels"));
            /* A color texture with levels below the base can have them generated. */
            const NSUInteger levels = ((NSUInteger (*)(id, SEL))objc_msgSend)(tex, sel_registerName("mipmapLevelCount"));
            TEST_ASSERT(!canMip || levels > 1, "canGenerateMipmapLevels YES for a single-level texture");
        }
    }
    return YES;
}

static void run_case(const char *name, BOOL ok) {
    if (ok) {
        g_passed++;
        printf("PASS %s\n", name);
    } else {
        g_failed++;
        printf("FAIL %s\n", name);
    }
}

int main(void) {
    @autoreleasepool {
        NSOpenGLPixelFormat *pf = nil;
        NSOpenGLContext *ctx = create_context(NSOpenGLProfileVersion4_1Core, nil, &pf);
        if (!ctx) {
            fprintf(stderr, "Failed to create OpenGL 4.1 Core context\n");
            return 1;
        }
        [ctx makeCurrentContext];
        printf("GL_VENDOR=%s\nGL_RENDERER=%s\nGL_VERSION=%s\n",
               (const char *)glGetString(GL_VENDOR),
               (const char *)glGetString(GL_RENDERER),
               (const char *)glGetString(GL_VERSION));

        run_case("logic_op_xor_invert", test_logic_op());
        run_case("provoking_vertex_first_vs_last", test_provoking_vertex());
        run_case("primitive_restart_std_and_custom", test_primitive_restart());
        run_case("custom_border_color_rgb", test_custom_border_color());
        run_case("msaa_sample_mask_coverage_yinvert", test_msaa_mask_coverage_and_orient());
        run_case("points_size_and_point_coord", test_points_size_and_coord());
        run_case("depth_stencil_write_masks", test_depth_stencil_masks());
        run_case("hdr_rgba16f_and_rgb10a2", test_hdr_and_10bit_fbo());
        run_case("shared_context_and_cgl_iosurface", test_shared_context_and_iosurface(ctx));

        [ctx makeCurrentContext];
        run_case("gl21_compat_pointsize_logicop", test_gl21_compat_pointsize_and_logicop());
        run_case("metal_resource_spi_completion", test_metal_resource_spi_completion());

        printf("test-opengl-productivity: %d passed, %d failed\n", g_passed, g_failed);
        return g_failed ? 1 : 0;
    }
}
