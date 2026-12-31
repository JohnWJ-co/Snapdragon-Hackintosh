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
        // A single graph may use up to 1/16 of the target machine's 32 GiB.
        // Pressure from active leases only affects admission, never execution.
        if (size > (2ULL << 30)) {
            error = "BNNS graph exceeds 2 GiB single-graph limit";
            return {};
        }
        if (size > limit) return graph;
        trim(limit - size, Clock::time_point::max());
        if (size > limit - resident) return graph;
        entries.push_back({source.digest, graph, Clock::now()});
        resident += size;
        return graph;
    }
};

inline GraphCache &graphs() {
    static GraphCache cache(1ULL << 30);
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
    bool tensor_buffer = false;
    uint32_t symbol = 0;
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
    std::set<std::string> explicit_outputs;
    for (auto &stmt : split_top_level(fn.body, ';')) {
        auto type = trim(stmt);
        if (type.rfind("tensor_buffer<", 0) != 0) continue;
        auto end = type.find('>');
        auto eq = type.find('=', end);
        if (eq != std::string::npos) explicit_outputs.insert(trim(type.substr(end + 1, eq - end - 1)));
    }
    auto params = split_top_level(fn.sig_params, ',');
    if (params.size() != proc.inputs) return "BNNS input count mismatch";
    proc.args.resize(count);
    symbols.name = job.name;
    symbols.aliases = job.aliases;
    symbols.return_names = fn.return_names;
    std::vector<std::string> input_names;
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
            arg.tensor_buffer = explicit_outputs.count(arg.name);
            if (arg.name != fn.return_names[i]) return "BNNS output symbol mismatch";
            continue;
        }
        CpuProcAst::ParamSpec input;
        auto param = trim(params[i - proc.outputs]);
        input.name = trim(param.substr(param.find_last_of(" \t\n") + 1));
        arg.tensor_buffer = param.rfind("tensor_buffer<", 0) == 0;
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
        input_names.push_back(input.name);
        symbols.inputs.push_back(std::move(input));
    }
    // ANE publishes lexical symbol tables. MIL return order (and therefore
    // BNNS argument order) can be a different permutation of the same names.
    for (auto &output : symbols.return_names) output += "@output";
    std::sort(symbols.return_names.begin(), symbols.return_names.end());
    std::sort(symbols.inputs.begin(), symbols.inputs.end(), [](auto &a, auto &b) { return a.name < b.name; });
    for (size_t i = 0; i < count; ++i) {
        auto &arg = proc.args[i];
        if (i < proc.outputs) {
            auto &names = symbols.return_names;
            arg.symbol = std::lower_bound(names.begin(), names.end(), arg.name + "@output") - names.begin();
        } else {
            const auto &input = input_names[i - proc.outputs];
            arg.symbol = std::lower_bound(symbols.inputs.begin(), symbols.inputs.end(), input,
                [](const auto &spec, const auto &name) { return spec.name < name; }) - symbols.inputs.begin();
        }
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
// The DSP byte API exposes the allocation, not IOSurface row metadata.
// Accept an inferred BGRA pitch only when exactly one candidate fits.
inline size_t bgra_pitch(size_t height, size_t width, size_t capacity) {
    const size_t row = width * 4;
    size_t pitch = cpu_io_detail::infer_bgra8_bpr(height, width, capacity);
    if (height == 1) return row;
    std::set<size_t> matches;
    for (size_t alignment : {1, 64, 128, 256}) {
        size_t candidate = (row + alignment - 1) & ~(alignment - 1);
        size_t bytes = candidate * height;
        if (bytes == capacity || cpu_io_detail::align_up_4k(bytes) == capacity) matches.insert(candidate);
    }
    if (matches.size() != 1) return 0;
    return matches.count(pitch) ? pitch : *matches.begin();
}

struct Surface {
    IOSurfaceRef ref = nullptr;
    uint32_t sid = 0;
    size_t pitch = 0;
    size_t row = 0;
    size_t rows = 1;
    Bytes data;
    ~Surface() { if (ref) CFRelease(ref); }

    bool prepare(uint32_t id, const Argument &arg, bool input) {
        sid = id;
        ref = IOSurfaceLookup(id);
        size_t capacity = 0;
        if (ref) capacity = IOSurfaceGetAllocSize(ref);
        else if (!dsp_query_iosurface_size(id, capacity)) return false;
        if (capacity < arg.bytes || capacity > maxScratch) return false;
        const auto &t = arg.tensor;
        row = pitch = arg.bytes;
        if (arg.bgra) {
            if (!input) return false;
            rows = t.shape[1];
            row = t.shape[2] * 4;
            if (ref && (IOSurfaceGetPixelFormat(ref) != 'BGRA' || IOSurfaceGetPlaneCount(ref) ||
                IOSurfaceGetWidth(ref) != row / 4 || IOSurfaceGetHeight(ref) != rows ||
                IOSurfaceGetBytesPerElement(ref) != 4)) return false;
            pitch = ref ? IOSurfaceGetBytesPerRow(ref) : bgra_pitch(rows, row / 4, capacity);
        } else if (!arg.tensor_buffer && t.rank >= 2) {
            size_t width = t.shape[t.rank - 1];
            size_t esz = element_bytes(t.data_type);
            row = width * esz;
            pitch = row;
            rows = arg.bytes / row;
            if (ref && IOSurfaceGetHeight(ref) > 1) {
                if (IOSurfaceGetWidth(ref) != width || IOSurfaceGetHeight(ref) < rows ||
                    IOSurfaceGetBytesPerElement(ref) != esz) return false;
                pitch = IOSurfaceGetBytesPerRow(ref);
            } else if (!ref) {
                size_t w, h, aligned;
                if (cpu_io_detail::use_bpr64_for_raw({uint32_t(width)}, rows * width, capacity,
                                                      esz, w, h, aligned, true)) pitch = aligned;
            }
        }
        if (pitch < row || pitch > capacity / rows) return false;
        data.resize(arg.bytes);
        if (!input) return true;
        Bytes raw;
        const uint8_t *base = nullptr;
        if (ref) {
            if (IOSurfaceLock(ref, kIOSurfaceLockReadOnly, nullptr)) return false;
            base = static_cast<const uint8_t *>(IOSurfaceGetBaseAddress(ref));
        } else {
            if (!dsp_read_iosurface_bytes(id, raw) || raw.size() < pitch * rows) return false;
            base = raw.data();
        }
        if (base && arg.bgra) {
            const size_t width = row / 4;
            for (size_t c = 0; c < 4; c++)
                for (size_t y = 0; y < rows; y++)
                    for (size_t x = 0; x < width; x++)
                        data[(c * rows + y) * width + x] = base[y * pitch + 4 * x + c];
        } else if (base) {
            for (size_t y = 0; y < rows; y++) memcpy(data.data() + y * row, base + y * pitch, row);
        }
        if (ref && IOSurfaceUnlock(ref, kIOSurfaceLockReadOnly, nullptr)) return false;
        return base != nullptr;
    }

    bool write() {
        if (!ref) {
            Bytes padded;
            if (pitch != row) {
                padded.resize(pitch * rows);
                for (size_t y = 0; y < rows; ++y) memcpy(padded.data() + y * pitch, data.data() + y * row, row);
            }
            auto &raw = padded.empty() ? data : padded;
            size_t capacity = 0;
            return dsp_write_iosurface_bytes(sid, raw.data(), raw.size(), &capacity) && capacity >= raw.size();
        }
        if (IOSurfaceLock(ref, 0, nullptr)) return false;
        auto ptr = static_cast<uint8_t *>(IOSurfaceGetBaseAddress(ref));
        if (ptr) {
            for (size_t y = 0; y < rows; ++y) memcpy(ptr + y * pitch, data.data() + y * row, row);
        }
        return !IOSurfaceUnlock(ref, 0, nullptr) && ptr;
    }
};

inline const char *run(const Plan &plan, unsigned index, const uint32_t *in, size_t ni,
                       const uint32_t *out, size_t no, std::vector<size_t> *pitches = nullptr) {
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
        if (pitches) pitches->push_back(buffers[i].pitch);
        if (!buffers[i].write()) return "BNNS IOSurface write failed";
    }
    return nullptr;
}

// Compare logical elements only, including for non-contiguous outputs.
inline CompareSummary compare(const Procedure &proc, std::vector<Bytes> &npu, std::vector<Bytes> &cpu,
                              const std::vector<size_t> &pitches = {}) {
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
        const size_t row = t.rank ? t.shape[t.rank - 1] * width : width;
        const size_t pitch = !arg.tensor_buffer && i < pitches.size() ? pitches[i] : row;
        if (pitch < row || pitch > std::min(npu[i].size(), cpu[i].size()) / (count * width / row)) {
            CompareSummary failure;
            failure.note = "BNNS truncated probe rows";
            return failure;
        }
        for (auto data : {&npu[i], &cpu[i]}) {
            Bytes dense(count * width);
            for (size_t j = 0; j < count; ++j) {
                size_t pos = 0, k = j;
                for (int d = t.rank - 1; d >= 0; --d) {
                    pos += (k % t.shape[d]) * t.stride[d];
                    k /= t.shape[d];
                }
                size_t byte = pos * width;
                if (pitch != row) byte = byte / row * pitch + byte % row;
                memcpy(dense.data() + j * width, data->data() + byte, width);
            }
            data->swap(dense);
        }
        specs.push_back({uint32_t(count), uint32_t(count), 1, width == 4, 0});
    }
    return compare_surface_bytes_strict(npu, cpu, specs);
}

} // namespace x1e_ane::bnns_mil
