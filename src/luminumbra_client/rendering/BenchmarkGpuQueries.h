#pragma once

#include "luminumbra_client/app/RenderMeasurement.h"
#include "passes/PassGlHelpers.h"
#include <glad/glad.h>

namespace Luminumbra::Rendering {
struct GlBenchmarkTimestamps {
    static bool supported() {
        GLint bits = 0;
        if (glGetQueryiv && glQueryCounter && glGetQueryObjectui64v)
            glGetQueryiv(GL_TIMESTAMP, GL_QUERY_COUNTER_BITS, &bits);
        return bits > 0 && glGenQueries && glDeleteQueries && glGetQueryObjectiv;
    }
    // Width of the GL_TIMESTAMP counter; timestamps wrap modulo 2^width. Zero when unknown.
    static unsigned counter_bits() {
        GLint bits = 0;
        if (glGetQueryiv)
            glGetQueryiv(GL_TIMESTAMP, GL_QUERY_COUNTER_BITS, &bits);
        return bits > 0 ? static_cast<unsigned>(bits) : 0u;
    }
    static void create(std::uint32_t* ids, std::size_t count) {
        // glCreateQueries materialises the objects so the labels below take effect;
        // glGenQueries alone leaves them unlabelable until first use.
        if (glCreateQueries) {
            glCreateQueries(GL_TIMESTAMP, static_cast<GLsizei>(count), ids);
        } else {
            glGenQueries(static_cast<GLsizei>(count), ids);
        }
        for (std::size_t i = 0; i < count; ++i) {
            PassGl::label_gl_object(GL_QUERY, ids[i], "gpu.timestamp");
        }
    }
    static void destroy(const std::uint32_t* ids, std::size_t count) {
        glDeleteQueries(static_cast<GLsizei>(count), ids);
    }
    static void stamp(std::uint32_t id) {
        glQueryCounter(id, GL_TIMESTAMP);
    }
    static bool available(std::uint32_t id) {
        GLint ready = GL_FALSE;
        glGetQueryObjectiv(id, GL_QUERY_RESULT_AVAILABLE, &ready);
        return ready == GL_TRUE;
    }
    static std::uint64_t result(std::uint32_t id) {
        GLuint64 value = 0;
        glGetQueryObjectui64v(id, GL_QUERY_RESULT, &value);
        return value;
    }
};
using BenchmarkGpuQueries = Client::Measurement::GpuQueryRing<GlBenchmarkTimestamps>;
} // namespace Luminumbra::Rendering
