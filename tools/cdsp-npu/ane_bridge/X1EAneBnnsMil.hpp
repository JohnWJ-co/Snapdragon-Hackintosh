/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include "X1EAneCpuRef.hpp"
#include "X1EAneCompare.hpp"
#include "X1EAneMilSource.hpp"
#include <array>
#include <list>

namespace x1e_ane::bnns_mil {

struct Graph {
    bnns_graph_t value{};
    ~Graph() { free(value.data); }
};

// Only the immutable graph is cached. Each call has a private context,
// including during shape discovery. A shared lease pins the graph until the
// last context has been destroyed, independently of the daemon's handle LRU.
class GraphCache {
    using Clock = std::chrono::steady_clock;
    struct Entry {
        std::string digest;
        std::shared_ptr<Graph> graph;
        Clock::time_point used;
    };
    std::mutex mu;
    std::list<Entry> entries;
    size_t resident = 0;
    const size_t limit;

    void trim(size_t target, Clock::time_point before) {
        for (auto it = entries.begin(); it != entries.end() && resident > target;) {
            if (it->used > before || it->graph.use_count() != 1) {
                ++it;
                continue;
            }
            resident -= it->graph->value.size;
            it = entries.erase(it);
        }
    }
public:
    explicit GraphCache(size_t bytes) : limit(bytes) {}

    size_t reclaim(std::chrono::seconds idle = std::chrono::seconds(60)) {
        std::lock_guard<std::mutex> lk(mu);
        const size_t previous = resident;
        trim(0, Clock::now() - idle);
        return previous - resident;
    }

    std::shared_ptr<Graph> acquire(const MilSource &source, const char *&error) {
        std::lock_guard<std::mutex> lk(mu);
        for (auto it = entries.begin(); it != entries.end(); ++it) {
            if (it->digest != source.digest) continue;
            it->used = Clock::now();
            entries.splice(entries.end(), entries, it);
            return it->graph;
        }
        auto graph = std::make_shared<Graph>();
        auto options = BNNSGraphCompileOptionsMakeDefault();
        BNNSGraphCompileOptionsSetMessageLogMask(options, (BNNSGraphMessageLevel)0);
        graph->value = BNNSGraphCompileFromFile(source.graph_path.c_str(), nullptr, options);
        BNNSGraphCompileOptionsDestroy(options);
        const size_t size = graph->value.size;
        if (!graph->value.data || !size) {
            error = "BNNS Graph compilation failed";
            return {};
        }
        if (size <= limit) trim(limit - size, Clock::time_point::max());
        if (size > limit - resident) {
            error = "BNNS graph exceeds available cache budget";
            return {};
        }
        entries.push_back({source.digest, graph, Clock::now()});
        resident += size;
        return graph;
    }
};

inline GraphCache &graphs() {
    static GraphCache cache(512ULL << 20);
    return cache;
}

struct Context {
    bnns_graph_context_t value;
    explicit Context(bnns_graph_t graph) : value(BNNSGraphContextMake(graph)) {}
    ~Context() { if (value.data) BNNSGraphContextDestroy(value); }
};

struct Argument {
    std::string name;
    BNNSTensor tensor{};
    size_t bytes = 0;
    bool bgra = false;
};

struct Procedure {
    std::string function;
    size_t inputs = 0;
    size_t outputs = 0;
    std::vector<Argument> args; // BNNS order is outputs followed by inputs.
    size_t workspace = 0;
};

struct Plan {
    std::shared_ptr<MilSource> source;
    std::vector<Procedure> procedures;
};

inline size_t element_bytes(BNNSDataType type) {
    switch (type) {
        case BNNSDataTypeUInt8: case BNNSDataTypeInt8: return 1;
        case BNNSDataTypeFloat16: case BNNSDataTypeInt16: case BNNSDataTypeUInt16: return 2;
        case BNNSDataTypeFloat32: case BNNSDataTypeInt32: case BNNSDataTypeUInt32: return 4;
        default: return 0;
    }
}

// Keep the physical layout described by the graph. In particular, the last
// logical row need not include trailing padding. Never infer a stride from
// the page-rounded IOSurface capacity.
static constexpr size_t maxScratch = 512ULL << 20;
inline bool extent(Argument &arg) {
    auto &t = arg.tensor;
    const size_t width = element_bytes(t.data_type);
    if (!width || t.rank > BNNS_MAX_TENSOR_DIMENSION) return false;
    std::vector<std::pair<size_t, size_t>> axes;
    for (unsigned d = 0; d < t.rank; ++d) {
        if (t.shape[d] <= 0 || t.shape[d] > UINT32_MAX || t.stride[d] < 0) return false;
        if (t.shape[d] > 1) axes.emplace_back(t.stride[d], t.shape[d] - 1);
    }
    std::sort(axes.begin(), axes.end());
    size_t span = 1;
    for (auto [stride, last] : axes) {
        if (stride < span || stride > (maxScratch / width - span) / last) return false;
        span += stride * last;
    }
    arg.bytes = width * span;
    return true;
}

inline bool set_shapes(bnns_graph_context_t context, const Procedure &proc) {
    if (BNNSGraphContextSetArgumentType(context, BNNSGraphArgumentTypeTensor)) return false;
    std::vector<std::array<uint64_t, BNNS_MAX_TENSOR_DIMENSION>> dims(proc.args.size());
    std::vector<bnns_graph_shape_t> shapes(proc.args.size());
    for (size_t i = 0; i < proc.args.size(); ++i) {
        auto &t = proc.args[i].tensor;
        shapes[i] = {t.rank, dims[i].data()};
        if (i >= proc.outputs) std::copy_n(t.shape, t.rank, dims[i].begin());
    }
    return BNNSGraphContextSetDynamicShapes(context, proc.function.c_str(), shapes.size(), shapes.data()) == 0;
}

inline const char *describe(bnns_graph_t graph, const ParsedMilFunc &fn, const MilJob &job,
                            Procedure &proc, CpuProcAst &symbols) {
    const char *name = fn.name.c_str();
    proc.function = fn.name;
    proc.inputs = BNNSGraphGetInputCount(graph, name);
    proc.outputs = BNNSGraphGetOutputCount(graph, name);
    if (!proc.inputs || !proc.outputs || proc.inputs >= 255 || proc.outputs > 255 - proc.inputs ||
        proc.outputs != fn.return_names.size()) return "BNNS invalid function IO counts";
    const size_t count = proc.inputs + proc.outputs;
    if (BNNSGraphGetArgumentCount(graph, name) != count) return "BNNS stateful arguments unsupported";
    std::vector<const char *> names(count);
    std::vector<const uint16_t *> factors(count);
    std::vector<size_t> lengths(count);
    if (BNNSGraphGetArgumentNames(graph, name, count, names.data()) ||
        BNNSGraphGetArgumentInterleaveFactors(graph, name, count, factors.data(), lengths.data()))
        return "BNNS argument metadata unavailable";
    Context ctx(graph);
    if (!ctx.value.data) return "BNNS context allocation failed";
    auto params = split_top_level(fn.sig_params, ',');
    if (params.size() != proc.inputs) return "BNNS input count mismatch";
    proc.args.resize(count);
    symbols.name = job.name;
    symbols.aliases = job.aliases;
    symbols.return_names = fn.return_names;
    for (size_t i = 0; i < count; ++i) {
        if (!names[i] || BNNSGraphGetArgumentPosition(graph, name, names[i]) != i)
            return "BNNS invalid argument position";
        Argument &arg = proc.args[i];
        arg.name = names[i];
        auto &t = arg.tensor;
        if (BNNSGraphContextGetTensor(ctx.value, name, names[i], true, &t) || t.rank > BNNS_MAX_TENSOR_DIMENSION)
            return "BNNS tensor descriptor unavailable";
        if (lengths[i] && (!factors[i] || lengths[i] != t.rank ||
            !std::all_of(factors[i], factors[i] + lengths[i], [](uint16_t f) { return f == 1; })))
            return "BNNS unsupported interleaved layout";
        if (i < proc.outputs) {
            if (arg.name != fn.return_names[i]) return "BNNS output symbol mismatch";
            continue;
        }
        CpuProcAst::ParamSpec input;
        auto param = trim(params[i - proc.outputs]);
        input.name = trim(param.substr(param.find_last_of(" \t\n") + 1));
        arg.bgra = param.rfind("pixel_buffer<", 0) == 0;
        if (!arg.bgra && input.name != arg.name) return "BNNS input symbol mismatch";
        auto shape = job.fmap.find(arg.name);
        if (shape != job.fmap.end()) {
            if (shape->second.size() != t.rank) return "BNNS input rank mismatch";
            std::copy(shape->second.begin(), shape->second.end(), t.shape);
        }
        for (unsigned d = 0; d < t.rank; d++) {
            if (t.shape[d] <= 0 || t.shape[d] > UINT32_MAX) return "BNNS unresolved input shape";
            input.default_shape.push_back(uint32_t(t.shape[d]));
        }
        symbols.inputs.push_back(std::move(input));
    }
    if (!set_shapes(ctx.value, proc)) return "BNNS dynamic shape not exact";
    proc.workspace = BNNSGraphContextGetWorkspaceSize(ctx.value, name);
    size_t bytes = proc.workspace;
    for (auto &arg : proc.args) {
        auto &t = arg.tensor;
        if (BNNSGraphContextGetTensor(ctx.value, name, arg.name.c_str(), true, &t) ||
            BNNSGraphTensorFillStrides(graph, name, arg.name.c_str(), &t) || !extent(arg))
            return "BNNS unsupported tensor stride, shape or dtype";
        if (arg.bgra && (t.rank != 3 || t.shape[0] != 4 || t.data_type != BNNSDataTypeUInt8 ||
            t.stride[2] != 1 || t.stride[1] != t.shape[2] || t.stride[0] != t.shape[1] * t.shape[2]))
            return "BNNS invalid BGRA tensor layout";
        t.name = nullptr; // Never retain a pointer into an evictable graph.
        if (bytes > maxScratch - arg.bytes) return "BNNS request exceeds scratch budget";
        bytes += arg.bytes;
    }
    return nullptr;
}

// BNNS accepts the result of pixel_buffer_to_tensor but not a pixel_buffer
// parameter. Fold just that boundary for the explicit 4-plane BGRA form.
inline NSData *adapt_pixels(NSString *file) {
    NSMutableString *text = [NSMutableString stringWithContentsOfFile:file encoding:NSUTF8StringEncoding error:nil];
    NSRegularExpression *pixel = [NSRegularExpression regularExpressionWithPattern:
        @"pixel_buffer<FMT_32BGRA,\\s*shape=\\[(\\d+),\\s*(\\d+)\\]>\\s+(\\w+)" options:0 error:nil];
    while (NSTextCheckingResult *m = [pixel firstMatchInString:text options:0 range:NSMakeRange(0, text.length)]) {
        NSString *height = [text substringWithRange:[m rangeAtIndex:1]];
        NSString *width = [text substringWithRange:[m rangeAtIndex:2]];
        NSString *name = [text substringWithRange:[m rangeAtIndex:3]];
        NSString *pattern = [NSString stringWithFormat:
            @"(tensor<uint8,\\s*\\[4,\\s*%@,\\s*%@\\]>\\s+\\w+)\\s*=\\s*pixel_buffer_to_tensor\\(input\\s*=\\s*%@\\)[^;]*;",
            height, width, name];
        auto conversion = [NSRegularExpression regularExpressionWithPattern:pattern options:0 error:nil];
        NSUInteger start = NSMaxRange(m.range);
        NSRange end = [text rangeOfString:@"->" options:0 range:NSMakeRange(start, text.length - start)];
        if (end.location == NSNotFound) return nil;
        auto cast = [conversion firstMatchInString:text options:0 range:NSMakeRange(start, end.location - start)];
        if (!cast) return nil;
        NSString *parameter = [text substringWithRange:[cast rangeAtIndex:1]];
        [text deleteCharactersInRange:cast.range];
        [text replaceCharactersInRange:m.range withString:parameter];
    }
    if ([text containsString:@"pixel_buffer"]) return nil;
    return [text dataUsingEncoding:NSUTF8StringEncoding];
}

inline const char *compile(NSURL *url, MilSourceStore &store, Plan &plan, CpuMilProgram &symbols) {
    std::string file;
    auto functions = read_mil_functions(url, file, symbols.is_e5_ane_mil, symbols.fail_reason);
    if (functions.empty()) return "BNNS missing MIL function";
    bool pixels = std::any_of(functions.begin(), functions.end(), [](auto &fn) {
        return fn.sig_params.find("pixel_buffer<") != std::string::npos;
    });
    NSData *translated = pixels ? adapt_pixels(@(file.c_str())) : nil;
    if (pixels && !translated) return "BNNS unsupported pixel buffer layout";
    plan.source = store.persist(@(file.c_str()), translated);
    if (!plan.source) return "BNNS source unavailable or disk budget exceeded";
    const char *error = nullptr;
    auto graph = graphs().acquire(*plan.source, error);
    if (!graph) return error;
    if (BNNSGraphGetFunctionCount(graph->value) != functions.size()) return "BNNS function count mismatch";
    for (auto &job : mil_jobs(functions, url.path.UTF8String)) {
        auto &proc = plan.procedures.emplace_back();
        auto &info = symbols.procs.emplace_back();
        if (auto reason = describe(graph->value, functions[job.fidx], job, proc, info)) return reason;
    }
    symbols.valid = !symbols.procs.empty();
    return symbols.valid ? nullptr : "BNNS empty program";
}

using Bytes = std::vector<uint8_t>;
struct Surface {
    IOSurfaceRef ref = nullptr;
    uint32_t sid = 0;
    Bytes data;
    ~Surface() { if (ref) CFRelease(ref); }

    bool prepare(uint32_t id, const Argument &arg, bool input) {
        const size_t needed = arg.bytes;
        sid = id;
        ref = IOSurfaceLookup(id);
        size_t capacity = 0;
        if (ref) capacity = IOSurfaceGetAllocSize(ref);
        else if (!dsp_query_iosurface_size(id, capacity)) return false;
        if (capacity < needed || capacity > maxScratch) return false;
        if (arg.bgra) {
            const size_t height = arg.tensor.shape[1], width = arg.tensor.shape[2];
            // The cross-process byte API supplies no pixel format or row pitch.
            if (!ref || !input || IOSurfaceGetPixelFormat(ref) != 'BGRA' || IOSurfaceGetPlaneCount(ref) ||
                IOSurfaceGetWidth(ref) != width || IOSurfaceGetHeight(ref) != height ||
                IOSurfaceGetBytesPerElement(ref) != 4) return false;
            size_t pitch = IOSurfaceGetBytesPerRow(ref);
            if (pitch < 4 * width || pitch > capacity / height) return false;
            data.resize(needed);
            if (IOSurfaceLock(ref, kIOSurfaceLockReadOnly, nullptr)) return false;
            auto base = static_cast<const uint8_t *>(IOSurfaceGetBaseAddress(ref));
            if (base) {
                for (size_t c = 0; c < 4; c++)
                    for (size_t y = 0; y < height; y++)
                        for (size_t x = 0; x < width; x++)
                            data[(c * height + y) * width + x] = base[y * pitch + 4 * x + c];
            }
            return !IOSurfaceUnlock(ref, kIOSurfaceLockReadOnly, nullptr) && base;
        }
        if (!ref && input) return dsp_read_iosurface_bytes(id, data) && data.size() >= needed;
        data.resize(needed);
        return !input || transfer(true);
    }

    bool transfer(bool input) {
        if (!ref) {
            size_t capacity = 0;
            return dsp_write_iosurface_bytes(sid, data.data(), data.size(), &capacity) && capacity >= data.size();
        }
        uint32_t flags = input ? kIOSurfaceLockReadOnly : 0;
        if (IOSurfaceLock(ref, flags, nullptr)) return false;
        void *ptr = IOSurfaceGetBaseAddress(ref);
        if (ptr) {
            if (input) memcpy(data.data(), ptr, data.size());
            else memcpy(ptr, data.data(), data.size());
        }
        return !IOSurfaceUnlock(ref, flags, nullptr) && ptr;
    }
};

inline const char *run(const Plan &plan, unsigned index, const uint32_t *in, size_t ni,
                       const uint32_t *out, size_t no) {
    if (index >= plan.procedures.size()) return "BNNS invalid procedure";
    auto &proc = plan.procedures[index];
    if (ni != proc.inputs || no != proc.outputs) return "BNNS IO count mismatch";
    const char *error = nullptr;
    auto graph = graphs().acquire(*plan.source, error);
    if (!graph) return error;
    Context ctx(graph->value);
    if (!ctx.value.data || !set_shapes(ctx.value, proc)) return "BNNS shape setup failed";
    const size_t count = proc.args.size();
    std::vector<Surface> buffers(count);
    std::vector<BNNSTensor> tensors(count);
    std::vector<bnns_graph_argument_t> args(count);
    for (size_t i = 0; i < count; ++i) {
        const bool input = i >= no;
        const uint32_t sid = input ? in[i - no] : out[i];
        const auto &arg = proc.args[i];
        if (!buffers[i].prepare(sid, arg, input)) return "BNNS invalid or truncated IOSurface";
        auto &t = tensors[i];
        t = arg.tensor;
        t.data = buffers[i].data.data();
        t.data_size_in_bytes = arg.bytes;
        args[i].tensor = &t;
    }
    void *memory = nullptr;
    if (posix_memalign(&memory, getpagesize(), std::max(size_t(1), proc.workspace)))
        return "BNNS workspace allocation failed";
    std::unique_ptr<void, decltype(&free)> scratch(memory, free);
    if (BNNSGraphContextExecute(ctx.value, proc.function.c_str(), count, args.data(), proc.workspace,
                                static_cast<char *>(memory))) return "BNNS execution failed";
    for (size_t i = 0; i < no; ++i) {
        const auto &actual = tensors[i];
        const auto &expected = proc.args[i].tensor;
        if (actual.data != buffers[i].data.data() || actual.data_type != expected.data_type ||
            actual.rank != expected.rank || !std::equal(actual.shape, actual.shape + actual.rank, expected.shape) ||
            !std::equal(actual.stride, actual.stride + actual.rank, expected.stride))
            return "BNNS output descriptor changed";
    }
    for (size_t i = 0; i < no; ++i) {
        if (!buffers[i].transfer(false)) return "BNNS IOSurface write failed";
    }
    return nullptr;
}

// Compare logical elements only, including for non-contiguous outputs.
inline CompareSummary compare(const Procedure &proc, std::vector<Bytes> &npu, std::vector<Bytes> &cpu) {
    std::vector<CompareTensorSpec> specs;
    for (size_t i = 0; i < proc.outputs; ++i) {
        const auto &arg = proc.args[i];
        const auto &t = arg.tensor;
        const size_t width = element_bytes(t.data_type);
        if ((t.data_type != BNNSDataTypeFloat16 && t.data_type != BNNSDataTypeFloat32) ||
            npu[i].size() < arg.bytes || cpu[i].size() < arg.bytes) {
            CompareSummary failure;
            failure.note = "BNNS incompatible probe output";
            return failure;
        }
        size_t count = 1;
        for (unsigned d = 0; d < t.rank; ++d) count *= t.shape[d];
        for (auto data : {&npu[i], &cpu[i]}) {
            Bytes dense(count * width);
            for (size_t j = 0; j < count; ++j) {
                size_t pos = 0, k = j;
                for (int d = t.rank - 1; d >= 0; --d) {
                    pos += (k % t.shape[d]) * t.stride[d];
                    k /= t.shape[d];
                }
                memcpy(dense.data() + j * width, data->data() + pos * width, width);
            }
            data->swap(dense);
        }
        specs.push_back({uint32_t(count), uint32_t(count), 1, width == 4, 0});
    }
    return compare_surface_bytes_strict(npu, cpu, specs);
}

} // namespace x1e_ane::bnns_mil
