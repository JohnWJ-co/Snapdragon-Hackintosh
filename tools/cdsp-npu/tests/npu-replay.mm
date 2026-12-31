/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// Read-only system-model smoke tests. Inputs and saved numerical results are synthetic.
#import <AVFoundation/AVFoundation.h>
#import <Accelerate/Accelerate.h>
#import <CoreML/CoreML.h>
#import <CoreText/CoreText.h>
#import <SoundAnalysis/SoundAnalysis.h>
#import <Vision/Vision.h>
#include <sys/stat.h>
#include "../ane_bridge/X1EAneBnnsMil.hpp"
#include "../ane_bridge/X1EAneEspressoCpu.hpp"
#include <chrono>
#include <map>

using Values = std::vector<float>;
using Results = std::map<std::string, Values>;
using Clock = std::chrono::steady_clock;
static NSString *const media = @"/System/Library/PrivateFrameworks/MediaAnalysis.framework/Resources";
static NSString *const sound = @"/System/Library/Frameworks/SoundAnalysis.framework/Resources";
static NSString *const search = @"/System/Library/PrivateFrameworks/EmbeddingCore.framework/Resources/SystemSearch/v10.0.0";
static NSString *const captions = @"/System/Library/PrivateFrameworks/CoreSceneUnderstanding.framework/Resources/image_captioning";

static float sample(size_t i) {
    return float(int((37 * i + 19) % 251) - 125) / 128;
}

// A repeatable sequence of gated noise bursts. No file, microphone or media library.
static float noise(uint32_t i) {
    uint32_t x = i * 747796405u + 2891336453u;
    x = (x ^ (x >> 16)) * 2246822519u;
    return (float(x >> 16) / 32768 - 1) * ((i % 8000 < 1800) ? 0.35f : 0.03f);
}

static CVPixelBufferRef picture(size_t w, size_t h) {
    CVPixelBufferRef buf = nullptr;
    if (CVPixelBufferCreate(nullptr, w, h, kCVPixelFormatType_32BGRA, nullptr, &buf)) return nullptr;
    CVPixelBufferLockBaseAddress(buf, 0);
    CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
    CGContextRef c = CGBitmapContextCreate(CVPixelBufferGetBaseAddress(buf), w, h, 8, CVPixelBufferGetBytesPerRow(buf),
                                           rgb, kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst);
    CGColorSpaceRelease(rgb);
    if (!c) {
        CVPixelBufferUnlockBaseAddress(buf, 0);
        CVPixelBufferRelease(buf);
        return nullptr;
    }
    CGContextScaleCTM(c, w / 800., h / 600.);
    CGContextSetRGBFillColor(c, .92, .95, 1, 1);
    CGContextFillRect(c, CGRectMake(0, 0, 800, 600));
    CGContextSetRGBStrokeColor(c, .1, .17, .32, 1);
    CGContextSetLineWidth(c, 16);
    for (auto p : {CGPointMake(110, 40), CGPointMake(300, 40), CGPointMake(80, 310), CGPointMake(360, 335)}) {
        CGContextMoveToPoint(c, 210, 220);
        CGContextAddLineToPoint(c, p.x, p.y);
    }
    CGContextStrokePath(c);
    CGContextSetRGBFillColor(c, .1, .4, .8, 1);
    CGContextFillRect(c, CGRectMake(150, 160, 120, 160));
    for (int x : {210, 580}) {
        CGContextSetRGBFillColor(c, .92, .65, .37, 1);
        if (x == 580) {
            for (int sign : {-1, 1}) {
                CGContextMoveToPoint(c, x, 380);
                CGContextAddLineToPoint(c, x + sign * 94, 470);
                CGContextAddLineToPoint(c, x + sign * 82, 350);
                CGContextFillPath(c);
            }
            CGContextFillEllipseInRect(c, CGRectMake(470, 60, 220, 265));
        }
        CGContextFillEllipseInRect(c, CGRectMake(x - 90, 290, 180, 180));
        CGContextSetRGBFillColor(c, .1, .08, .04, 1);
        for (int dx : {-38, 22}) CGContextFillEllipseInRect(c, CGRectMake(x + dx, 391, 16, 17));
        CGContextFillEllipseInRect(c, CGRectMake(x - 10, 362, 20, 14));
        CGContextSetLineWidth(c, 4);
        CGContextMoveToPoint(c, x - 30, 344);
        CGContextAddQuadCurveToPoint(c, x, 319, x + 30, 344);
        CGContextStrokePath(c);
    }
    CTFontRef font = CTFontCreateWithName(CFSTR("Helvetica-Bold"), 46, nullptr);
    NSAttributedString *text = [[NSAttributedString alloc] initWithString:@"SYNTHETIC TEST  12345"
        attributes:@{(__bridge id)kCTFontAttributeName: (__bridge id)font}];
    CTLineRef line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)text);
    CGContextSetTextPosition(c, 95, 510);
    CTLineDraw(line, c);
    CFRelease(line);
    CFRelease(font);
    CGContextRelease(c);
    CVPixelBufferUnlockBaseAddress(buf, 0);
    return buf;
}

static void add_box(Values &v, CGRect b) {
    for (double n : {b.origin.x, b.origin.y, b.size.width, b.size.height}) v.push_back(n);
}

static bool vision(VNRequest *request, bool cpu, Results &out, NSError **error) {
    // The accurate recognizer on macOS 27 also submits nested ANE requests
    // when all exposed stages select the CPU. Keep both references comparable.
    if ([request isKindOfClass:VNRecognizeTextRequest.class])
        ((VNRecognizeTextRequest *)request).recognitionLevel = VNRequestTextRecognitionLevelFast;
    if (cpu) {
        NSDictionary *stages = [request supportedComputeStageDevicesAndReturnError:error];
        if (!stages) return false;
        for (VNComputeStage stage in stages) {
            bool assigned = false;
            for (id device in stages[stage]) {
                if ([device isKindOfClass:MLCPUComputeDevice.class]) {
                    [request setComputeDevice:device forComputeStage:stage];
                    assigned = true;
                    break;
                }
            }
            if (!assigned) return false;
        }
    }
    CVPixelBufferRef buf = picture(800, 600);
    if (!buf) return false;
    auto handler = [[VNImageRequestHandler alloc] initWithCVPixelBuffer:buf options:@{}];
    bool ok = [handler performRequests:@[request] error:error];
    CVPixelBufferRelease(buf);
    if (!ok) return false;
    auto &v = out["result"];
    printf(" observations=%lu", (unsigned long)request.results.count);
    std::map<std::string, float> classes;
    for (VNObservation *o in request.results) {
        if ([o isKindOfClass:VNClassificationObservation.class]) {
            classes[((VNClassificationObservation *)o).identifier.UTF8String] = o.confidence;
            continue;
        }
        if (![o isKindOfClass:VNFeaturePrintObservation.class] && ![o isKindOfClass:VNSaliencyImageObservation.class])
            v.push_back(o.confidence);
        if ([o isKindOfClass:VNDetectedObjectObservation.class]) add_box(v, ((VNDetectedObjectObservation *)o).boundingBox);
        if ([o isKindOfClass:VNRecognizedObjectObservation.class]) {
            for (VNClassificationObservation *label in ((VNRecognizedObjectObservation *)o).labels)
                classes[label.identifier.UTF8String] = label.confidence;
        } else if ([o isKindOfClass:VNFaceObservation.class]) {
            auto points = ((VNFaceObservation *)o).landmarks.allPoints;
            for (NSUInteger i = 0; i < points.pointCount; ++i) {
                v.push_back(points.normalizedPoints[i].x);
                v.push_back(points.normalizedPoints[i].y);
            }
        } else if ([o isKindOfClass:VNHumanBodyPoseObservation.class]) {
            NSDictionary *points = [(VNHumanBodyPoseObservation *)o recognizedPointsForGroupKey:VNHumanBodyPoseObservationJointsGroupNameAll error:error];
            if (!points) return false;
            for (NSString *key in [points.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
                VNRecognizedPoint *p = points[key];
                v.push_back(p.x);
                v.push_back(p.y);
                v.push_back(p.confidence);
            }
        } else if ([o isKindOfClass:VNFeaturePrintObservation.class]) {
            auto f = (VNFeaturePrintObservation *)o;
            if (f.elementType != VNElementTypeFloat || f.data.length != 4 * f.elementCount) return false;
            auto ptr = static_cast<const float *>(f.data.bytes);
            v.insert(v.end(), ptr, ptr + f.elementCount);
        } else if ([o isKindOfClass:VNSaliencyImageObservation.class]) {
            auto p = ((VNSaliencyImageObservation *)o).pixelBuffer;
            if (!p || CVPixelBufferGetPixelFormatType(p) != kCVPixelFormatType_OneComponent32Float) return false;
            CVPixelBufferLockBaseAddress(p, kCVPixelBufferLock_ReadOnly);
            for (size_t y = 0; y < CVPixelBufferGetHeight(p); ++y) {
                auto row = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddress(p)) + y * CVPixelBufferGetBytesPerRow(p);
                auto values = reinterpret_cast<const float *>(row);
                v.insert(v.end(), values, values + CVPixelBufferGetWidth(p));
            }
            CVPixelBufferUnlockBaseAddress(p, kCVPixelBufferLock_ReadOnly);
        } else if ([o isKindOfClass:VNRecognizedTextObservation.class]) {
            auto t = [[(VNRecognizedTextObservation *)o topCandidates:1] firstObject];
            v.push_back(t.confidence);
            for (NSUInteger j = 0; j < t.string.length; ++j) v.push_back([t.string characterAtIndex:j]);
        }
    }
    for (auto &[name, score] : classes) v.push_back(score);
    if (v.empty()) v.push_back(0); // A completed detection with no matches.
    return true;
}

@interface AudioObserver : NSObject<SNResultsObserving> {
@public
    Values scores;
    dispatch_semaphore_t done;
    NSError *failure;
}
@end
@implementation AudioObserver
- (void)request:(id<SNRequest>)request didProduceResult:(SNClassificationResult *)result {
    std::map<std::string, float> row;
    for (SNClassification *c in result.classifications) row[c.identifier.UTF8String] = c.confidence;
    for (auto &[key, value] : row) scores.push_back(value);
}
- (void)request:(id<SNRequest>)request didFailWithError:(NSError *)error {
    failure = error;
    dispatch_semaphore_signal(done);
}
- (void)requestDidComplete:(id<SNRequest>)request { dispatch_semaphore_signal(done); }
@end

static MLModel *load(NSString *dir, NSString *name, NSString *function, bool cpu, NSError **error) {
    NSString *path = [dir stringByAppendingPathComponent:[name stringByAppendingPathExtension:@"mlmodelc"]];
    auto cfg = [MLModelConfiguration new];
    cfg.computeUnits = cpu ? MLComputeUnitsCPUOnly : MLComputeUnitsCPUAndNeuralEngine;
    if (function) cfg.functionName = function;
    return [MLModel modelWithContentsOfURL:[NSURL fileURLWithPath:path] configuration:cfg error:error];
}

static bool audio(bool cpu, Results &out, NSError **error) {
    MLModel *model = load(sound, @"SNSoundClassifierVersion1Model", nil, cpu, error);
    if (!model) return false;
    auto request = [[SNClassifySoundRequest alloc] initWithMLModel:model error:error];
    if (!request) return false;
    auto observer = [AudioObserver new];
    observer->done = dispatch_semaphore_create(0);
    auto format = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:48000 channels:1];
    auto analyzer = [[SNAudioStreamAnalyzer alloc] initWithFormat:format];
    if (![analyzer addRequest:request withObserver:observer error:error]) return false;
    for (int offset = 0; offset < 144000; offset += 4800) {
        auto buf = [[AVAudioPCMBuffer alloc] initWithPCMFormat:format frameCapacity:4800];
        buf.frameLength = 4800;
        for (int i = 0; i < 4800; ++i) buf.floatChannelData[0][i] = noise(i + offset);
        [analyzer analyzeAudioBuffer:buf atAudioFramePosition:offset];
    }
    [analyzer completeAnalysis];
    if (dispatch_semaphore_wait(observer->done, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC))) return false;
    if (observer->failure) *error = observer->failure;
    if (observer->failure || observer->scores.empty()) return false;
    out["scores"] = std::move(observer->scores);
    return true;
}

static bool predict(MLModel *model, Results &out, NSError **error) {
    auto inputs = [NSMutableDictionary dictionary];
    auto descriptions = model.modelDescription.inputDescriptionsByName;
    NSDictionary *scalars = @{@"fps": @30, @"width": @800, @"height": @600, @"target_avqt": @4, @"indices": @19};
    for (NSString *name in descriptions) {
        MLFeatureDescription *f = descriptions[name];
        if (f.type == MLFeatureTypeImage) {
            auto c = f.imageConstraint;
            CVPixelBufferRef p = picture(c.pixelsWide, c.pixelsHigh);
            if (!p) return false;
            inputs[name] = [MLFeatureValue featureValueWithPixelBuffer:p];
            CVPixelBufferRelease(p);
            continue;
        }
        if (f.type != MLFeatureTypeMultiArray) return false;
        auto c = f.multiArrayConstraint;
        auto a = [[MLMultiArray alloc] initWithShape:c.shape dataType:c.dataType error:error];
        if (!a) return false;
        const bool audioInput = [name isEqual:@"audioSamples"];
        NSNumber *scalar = scalars[name];
        for (NSInteger i = 0; i < a.count; ++i) {
            if (scalar) a[i] = scalar;
            else if (a.dataType == MLMultiArrayDataTypeInt32) a[i] = @((i * 37 + 19) % 997 + 1);
            else a[i] = @(audioInput ? noise(i) : sample(i));
        }
        inputs[name] = [MLFeatureValue featureValueWithMultiArray:a];
    }
    auto provider = [[MLDictionaryFeatureProvider alloc] initWithDictionary:inputs error:error];
    if (!provider) return false;
    id<MLFeatureProvider> result = [model predictionFromFeatures:provider error:error];
    if (!result) return false;
    for (NSString *name in result.featureNames) {
        auto value = [result featureValueForName:name];
        if (value.type == MLFeatureTypeString) continue; // classifier scores carry the numerical result
        auto &v = out[name.UTF8String];
        if (value.type == MLFeatureTypeMultiArray) {
            auto a = value.multiArrayValue;
            for (NSInteger i = 0; i < a.count; ++i) v.push_back(a[i].floatValue);
        } else if (value.type == MLFeatureTypeDictionary) {
            auto d = value.dictionaryValue;
            for (id k in [d.allKeys sortedArrayUsingSelector:@selector(compare:)]) v.push_back([d[k] floatValue]);
        } else if (value.type == MLFeatureTypeDouble) v.push_back(value.doubleValue);
        else if (value.type == MLFeatureTypeInt64) v.push_back(value.int64Value);
        else return false;
    }
    return !out.empty();
}

// Some OS images ship only a MIL program and weights under the mubb .mlmodelc
// name. Read it in place with Accelerate if the public MLModel loader declines it.
static bool mil_reference(NSString *path, NSString *function, Results &out) {
    using namespace x1e_ane;
    std::string file, reason;
    bool e5 = false;
    auto functions = read_mil_functions([NSURL fileURLWithPath:path], file, e5, reason);
    if (functions.empty()) return false;
    bnns_mil::Graph graph;
    auto options = BNNSGraphCompileOptionsMakeDefault();
    graph.value = BNNSGraphCompileFromFile(file.c_str(), nullptr, options);
    BNNSGraphCompileOptionsDestroy(options);
    if (!graph.value.data) return false;
    for (const auto &job : mil_jobs(functions, path.UTF8String)) {
        const auto &fn = functions[job.fidx];
        if (fn.name != function.UTF8String) continue;
        bnns_mil::Procedure proc;
        CpuProcAst symbols;
        if (bnns_mil::describe(graph.value, fn, job, proc, symbols)) return false;
        bnns_mil::Context ctx(graph.value);
        if (!ctx.value.data || !bnns_mil::set_shapes(ctx.value, proc)) return false;
        std::vector<bnns_graph_argument_t> args(proc.args.size());
        std::vector<bnns_mil::Bytes> buffers(args.size());
        for (size_t i = 0; i < args.size(); ++i) {
            auto &t = proc.args[i].tensor;
            if (t.data_type != BNNSDataTypeFloat16 && t.data_type != BNNSDataTypeFloat32) return false;
            buffers[i].resize(proc.args[i].bytes);
            t.data = buffers[i].data();
            t.data_size_in_bytes = buffers[i].size();
            args[i].tensor = &t;
        }
        auto transfer = [&](size_t index, Values *values) {
            auto &t = proc.args[index].tensor;
            size_t count = 1;
            for (unsigned d = 0; d < t.rank; ++d) count *= t.shape[d];
            for (size_t i = 0; i < count; ++i) {
                size_t offset = 0, k = i;
                for (int d = int(t.rank) - 1; d >= 0; --d) {
                    offset += (k % t.shape[d]) * t.stride[d];
                    k /= t.shape[d];
                }
                auto step = [&](auto *ptr) {
                    if (values) values->push_back(ptr[offset]);
                    else ptr[offset] = sample(i);
                };
                if (t.data_type == BNNSDataTypeFloat16) step(static_cast<__fp16 *>(t.data));
                else step(static_cast<float *>(t.data));
            }
        };
        for (size_t i = proc.outputs; i < args.size(); ++i) transfer(i, nullptr);
        void *ptr = nullptr;
        if (posix_memalign(&ptr, getpagesize(), std::max<size_t>(1, proc.workspace))) return false;
        std::unique_ptr<void, decltype(&free)> scratch(ptr, free);
        if (BNNSGraphContextExecute(ctx.value, fn.name.c_str(), args.size(), args.data(), proc.workspace,
                                    static_cast<char *>(ptr))) return false;
        for (size_t i = 0; i < proc.outputs; ++i) transfer(i, &out[proc.args[i].name]);
        return true;
    }
    return false;
}

// Explicit opt-in diagnostics. Public Vision requests may choose different
// networks. Exercise the exact MediaAnalysis graphs without any client hooks.
static bool espresso(NSString *name, NSString *configuration, bool cpu, Results &out) {
    using namespace x1e_ane;
    EspressoCpuApi api;
    if (!api.load_symbols() || !api.select_configuration) return false;
    void *context = api.create_context(cpu ? 0 : 10007, -1);
    if (!context) return false;
    std::unique_ptr<void, decltype(api.context_destroy)> ctx(context, api.context_destroy);
    std::unique_ptr<void, decltype(api.plan_destroy)> plan(api.create_plan(context, 0), api.plan_destroy);
    auto path = [media stringByAppendingPathComponent:[name stringByAppendingString:@".espresso.net"]];
    EspressoNetHandle net;
    if (!plan || api.plan_add_network(plan.get(), path.fileSystemRepresentation, cpu ? 65568 : 65552, &net) ||
        api.select_configuration(net, configuration.UTF8String) || api.plan_build(plan.get())) return false;
    std::vector<EspressoBuffer> inputs, outputs;
    for (bool input : {true, false}) {
        auto &buffers = input ? inputs : outputs;
        buffers.reserve(16);
        for (int i = 0; i < 16; ++i) {
            auto blob = (input ? api.get_input_blob_name : api.get_output_blob_name)(net, i);
            if (!blob) break;
            auto &b = buffers.emplace_back();
            if (!EspressoCpuPlan::bind_blob(api, net, blob, !input, b) || b.storage_type != 65568) return false;
            if (b.batch_number != 1 || !b.width || !b.height || !b.channels || !b.stride_width ||
                (b.height > 1 && !b.stride_height) || (b.channels > 1 && !b.stride_channels)) return false;
            if (input) {
                if (b.channels != 3) return false;
                for (size_t c = 0; c < b.channels; ++c) {
                    for (size_t y = 0; y < b.height; ++y) {
                        for (size_t x = 0; x < b.width; ++x) {
                            const size_t index = c * b.stride_channels + y * b.stride_height + x * b.stride_width;
                            static_cast<float *>(b.data)[index] = sample((c * b.height + y) * b.width + x);
                        }
                    }
                }
            }
        }
    }
    if (inputs.empty() || outputs.empty() || api.plan_execute_sync(plan.get())) return false;
    for (size_t i = 0; i < outputs.size(); ++i) {
        const auto &b = outputs[i];
        auto &v = out[std::to_string(i)];
        for (size_t c = 0; c < b.channels; ++c)
            for (size_t y = 0; y < b.height; ++y)
                for (size_t x = 0; x < b.width; ++x)
                    v.push_back(static_cast<float *>(b.data)[c * b.stride_channels + y * b.stride_height + x * b.stride_width]);
    }
    return true;
}

static bool report(NSString *name, Results &out, NSString *save, NSString *compare) {
    NSString *file = [name stringByAppendingPathExtension:@"plist"];
    NSDictionary *ref = compare ? [NSDictionary dictionaryWithContentsOfFile:[compare stringByAppendingPathComponent:file]] : nil;
    if (compare && (!ref || ref.count != out.size())) {
        printf(" missing reference or different output count");
        return false;
    }
    auto data = [NSMutableDictionary dictionary];
    bool same = true;
    for (auto &[label, v] : out) {
        NSString *key = @(label.c_str());
        NSData *r = ref[key];
        if (v.empty() || (compare && (![r isKindOfClass:NSData.class] || r.length != v.size() * sizeof(float)))) {
            printf(" output %s has a different length", label.c_str());
            return false;
        }
        const auto *expected = static_cast<const float *>(r.bytes);
        double aa = 0, ab = 0, bb = 0, delta = 0;
        for (size_t i = 0; i < v.size(); ++i) {
            double a = v[i], b = compare ? expected[i] : 0;
            if (!std::isfinite(a) || !std::isfinite(b)) return false;
            aa += a * a;
            ab += a * b;
            bb += b * b;
            delta = std::max(delta, std::abs(a - b));
        }
        printf(" %s n=%zu first=%.7g norm=%.7g", label.c_str(), v.size(), v.front(), sqrt(aa));
        if (compare) {
            const double cos = aa && bb ? ab / sqrt(aa * bb) : double(aa == bb);
            printf(" cos=%.9f max_abs=%.7g", cos, delta);
            same &= cos >= 0.99; // half precision and the resize of another GPU stay far above this
        }
        if (save) data[key] = [NSData dataWithBytes:v.data() length:v.size() * sizeof(float)];
    }
    return same && !out.empty() && (!save || [data writeToFile:[save stringByAppendingPathComponent:file] atomically:YES]);
}

int main(int argc, char **argv) { @autoreleasepool {
    setbuf(stdout, nullptr);
    bool cpu = false, extra = false;
    NSString *save = nil, *compare = nil, *only = nil;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--cpu")) cpu = true;
        else if (!strcmp(argv[i], "--espresso")) extra = true;
        else if (!strcmp(argv[i], "--save") && i + 1 < argc) save = @(argv[++i]);
        else if (!strcmp(argv[i], "--compare") && i + 1 < argc) compare = @(argv[++i]);
        else if (!strcmp(argv[i], "--only") && i + 1 < argc) only = @(argv[++i]);
        else {
            fprintf(stderr, "Usage: %s [--cpu] [--espresso] [--only prefix] [--save dir] [--compare dir]\n", argv[0]);
            return 2;
        }
    }
    if (save && compare && [save.stringByStandardizingPath isEqual:compare.stringByStandardizingPath]) return 2;
    if (save && ![NSFileManager.defaultManager createDirectoryAtPath:save withIntermediateDirectories:YES
                                                   attributes:@{NSFilePosixPermissions: @0700} error:nil]) return 2;
    int count = 0, failures = 0;
    auto run = [&](NSString *name, auto work) {
        if (only && ![name hasPrefix:only]) return;
        @autoreleasepool {
            ++count;
            NSError *error = nil;
            Results out;
            auto start = Clock::now();
            printf("%s", name.UTF8String);
            bool ok = false;
            @try {
                ok = work(out, &error);
                printf(" ms=%.2f", std::chrono::duration<double, std::milli>(Clock::now() - start).count());
                if (ok) ok = report(name, out, save, compare);
            } @catch (NSException *exception) {
                printf(" %s", exception.name.UTF8String);
                ok = false;
            }
            if (!ok) {
                ++failures;
                if (error) printf(" %s code=%ld", error.domain.UTF8String, (long)error.code);
            }
            puts(ok ? " OK" : " FAIL");
        }
    };
    puts(cpu ? "CPUOnly" : "Vision picks the device, Core ML uses CPUAndNeuralEngine");
    NSDictionary *requests = @{@"faces": VNDetectFaceRectanglesRequest.class,
                               @"landmarks": VNDetectFaceLandmarksRequest.class,
                               @"pose": VNDetectHumanBodyPoseRequest.class,
                               @"animals": VNRecognizeAnimalsRequest.class,
                               @"saliency": VNGenerateAttentionBasedSaliencyImageRequest.class,
                               @"classify": VNClassifyImageRequest.class,
                               @"scene": VNGenerateImageFeaturePrintRequest.class,
                               @"text": VNRecognizeTextRequest.class};
    for (NSString *name in [requests.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
        run([@"vision-" stringByAppendingString:name], [&](Results &out, NSError **err) {
            return vision([requests[name] new], cpu, out, err);
        });
    }
    run(@"sound-classify", [&](Results &out, NSError **err) { return audio(cpu, out, err); });
    auto direct = [&](NSString *dir, NSString *name, NSString *function = nil) {
        NSString *title = function ? [NSString stringWithFormat:@"%@-%@", name, function] : name;
        run(title, [&](Results &out, NSError **err) {
            MLModel *model = load(dir, name, function, cpu, err);
            if (model) return predict(model, out, err);
            if (![name isEqual:@"mubb_md10"]) return false;
            printf(" MLModel not loaded, BNNS-CPU");
            return mil_reference([dir stringByAppendingPathComponent:@"mubb_md10.mlmodelc"], function, out);
        });
    };
    for (NSString *name in @[@"SNVGGishEmbeddingModel", @"SNSoundPrintAEmbeddingModel", @"SNAudioQualityModel"])
        direct(sound, name);
    for (NSString *name in @[@"md10-token-encoder", @"md10-text-encoder"])
        for (NSString *fn in @[@"main_ctx_77", @"main_ctx_512"]) direct(search, name, fn);
    for (NSString *name in @[@"MonzaV4_1", @"orca_MD5", @"orca_MD8"]) direct(media, name);
    for (NSString *fn in @[@"main_image", @"main_video"]) direct(media, @"mubb_md10", fn);
    for (NSString *ver in @[@"10", @"8"]) {
        run([@"bridge-v" stringByAppendingString:ver], [&](Results &out, NSError **err) {
            NSString *needle = [NSString stringWithFormat:@"mica_v%@.", ver];
            for (NSString *file in [NSFileManager.defaultManager enumeratorAtPath:captions]) {
                if (![file containsString:needle] || ![file hasSuffix:@"_bridge_kmeans-8bit-cgs8.mlmodelc"]) continue;
                MLModel *model = load(captions, file.stringByDeletingPathExtension, nil, cpu, err);
                return model && predict(model, out, err);
            }
            return false;
        });
    }
    if (extra) {
        NSDictionary *models = @{@"cnn_human_pose": @[@"192x192", @"192x320", @"256x256", @"320x192"],
                                 @"cnn_pets_detector_v2": @[@"288x512", @"320x480", @"384x512", @"448x448",
                                                            @"480x320", @"512x288", @"512x384"]};
        for (NSString *name in [models.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
            for (NSString *size in models[name]) {
                run([NSString stringWithFormat:@"%@-%@", name, size], [&](Results &out, NSError **) {
                    return espresso(name, [@"res_" stringByAppendingString:size], cpu, out);
                });
            }
        }
    }
    printf("ran %d, failed %d\n", count, failures);
    return count && !failures ? 0 : 1;
}}
