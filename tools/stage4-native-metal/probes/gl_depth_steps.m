// SPDX-License-Identifier: MIT
// clang -O2 -fobjc-arc gl_depth_steps.m -framework Foundation -framework OpenGL -o gl_depth_steps
//
// Draws 1024 tiles through OpenGL at the depths WebRender uses, one step of a 24-bit depth buffer apart, and reads the
// depth buffer back. Every value must be within half a step and no two neighbours may be equal. The second part checks
// clipping and glDepthRange at the ends of the range.
#define GL_SILENCE_DEPRECATION
#import <Foundation/Foundation.h>
#import <OpenGL/OpenGL.h>
#import <OpenGL/gl3.h>
#include <math.h>

enum { kGrid = 32, kTile = 16, kSize = kGrid * kTile, kCount = kGrid * kGrid };

static const char *kVertex = "#version 150\n"
                             "in vec2 corner; in vec3 tile;\n"
                             "void main() { gl_Position = vec4(tile.xy + corner, tile.z, 1.0); }";
static const char *kFragment = "#version 150\nout vec4 c; void main() { c = vec4(1.0); }";
static float depth[kSize * kSize];

static GLuint compile(GLenum type, const char *source) {
    const GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);
    return shader;
}

static void draw(const float *z, float clear) {
    float tiles[kCount][3];
    for (int i = 0; i < kCount; i++) {
        tiles[i][0] = -1 + 2.f * (i % kGrid) / kGrid;
        tiles[i][1] = -1 + 2.f * (i / kGrid) / kGrid;
        tiles[i][2] = z[i];
    }
    glBufferData(GL_ARRAY_BUFFER, sizeof tiles, tiles, GL_STREAM_DRAW);
    glClearDepth(clear);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, kCount);
    glReadPixels(0, 0, kSize, kSize, GL_DEPTH_COMPONENT, GL_FLOAT, depth);
}

static float tileDepth(int i) { return depth[(i / kGrid * kTile + kTile / 2) * kSize + i % kGrid * kTile + kTile / 2]; }

int main(void) {
    const CGLPixelFormatAttribute attributes[] = {
        kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_3_2_Core, kCGLPFAAccelerated, 0};
    CGLPixelFormatObj format = NULL;
    CGLContextObj context = NULL;
    GLint n = 0;
    CGLChoosePixelFormat(attributes, &format, &n);
    if (!format || CGLCreateContext(format, NULL, &context) || CGLSetCurrentContext(context)) {
        fprintf(stderr, "no accelerated OpenGL context\n");
        return 2;
    }
    printf("%s\n", glGetString(GL_RENDERER));
    GLuint frame, colour, vao, buffers[2];
    glGenFramebuffers(1, &frame);
    glBindFramebuffer(GL_FRAMEBUFFER, frame);
    glGenTextures(1, &colour);
    glBindTexture(GL_TEXTURE_2D, colour);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, kSize, kSize, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, colour, 0);
    const GLuint program = glCreateProgram();
    glAttachShader(program, compile(GL_VERTEX_SHADER, kVertex));
    glAttachShader(program, compile(GL_FRAGMENT_SHADER, kFragment));
    glBindAttribLocation(program, 0, "corner");
    glBindAttribLocation(program, 1, "tile");
    glLinkProgram(program);
    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) return 2;
    glUseProgram(program);
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(2, buffers);
    const float step = 2.f / kGrid, corners[] = {0, 0, step, 0, 0, step, step, step};
    glBindBuffer(GL_ARRAY_BUFFER, buffers[0]);
    glBufferData(GL_ARRAY_BUFFER, sizeof corners, corners, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
    glBindBuffer(GL_ARRAY_BUFFER, buffers[1]);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 0, NULL);
    glVertexAttribDivisor(1, 1);
    glViewport(0, 0, kSize, kSize);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_ALWAYS);

    const GLenum formats[] = {GL_DEPTH_COMPONENT24, GL_DEPTH_COMPONENT32F, GL_DEPTH24_STENCIL8};
    const char *names[] = {"depth24", "depth32f", "depth24_stencil8"};
    int failures = 0;
    for (int f = 0; f < 3; f++) {
        GLuint target;
        glGenRenderbuffers(1, &target);
        glBindRenderbuffer(GL_RENDERBUFFER, target);
        glRenderbufferStorage(GL_RENDERBUFFER, formats[f], kSize, kSize);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, target);
        float z[kCount];
        for (int i = 0; i < kCount; i++) z[i] = -(2.0 * i - 1) * ldexp(1, -23);
        glDepthRange(0, 1);
        draw(z, 1);
        int close = 0, merged = 0;
        for (int i = 0; i < kCount; i++) {
            close += fabs(tileDepth(i) - (0.5 - (2.0 * i - 1) * ldexp(1, -24))) <= ldexp(1, -24);
            merged += i && tileDepth(i) == tileDepth(i - 1);
        }
        // z outside [-1, 1] is clipped and leaves the clear value. The two ranges map -1..1 to 0..1 and to 0.2..0.8.
        const float ends[] = {-1.5f, -1, -0.5f, 0, 0.5f, 1, 1.5f};
        int wrong = 0;
        for (int i = 0; i < kCount; i++) z[i] = ends[i % 7];
        for (int range = 0; range < 2; range++) {
            const double near = range ? 0.2 : 0, far = range ? 0.8 : 1;
            glDepthRange(near, far);
            draw(z, 0.125f);
            for (int i = 0; i < kCount; i++) {
                const double want = fabsf(z[i]) > 1 ? 0.125 : near + (z[i] + 1) / 2 * (far - near);
                wrong += fabs(tileDepth(i) - want) > 1e-6;
            }
        }
        const int error = glGetError();
        printf("%-17s correct %4d of %d, merged neighbours %3d, range errors %d, GL error %x\n", names[f], close,
               kCount, merged, wrong, error);
        failures += close != kCount || merged || wrong || error;
    }
    return failures != 0;
}
