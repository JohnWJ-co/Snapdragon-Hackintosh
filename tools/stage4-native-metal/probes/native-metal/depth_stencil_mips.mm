// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#define REQUIRE(X) do{if (!(X)) {std::printf("FAIL line=%d %s\n",__LINE__,#X);return false;}}while(0)
static bool finish(id<MTLCommandBuffer> cb) {
    [cb commit]; [cb waitUntilCompleted];
    if (cb.status!=MTLCommandBufferStatusCompleted) {
        std::printf("GPU_ERROR status=%lu code=%ld\n",(unsigned long)cb.status,(long)cb.error.code);
        return false;
    }
    return true;
}
static bool run(id<MTLDevice> dev,id<MTLCommandQueue> queue,bool heap,NSUInteger layers) {
    const NSUInteger W=129,H=97,mips=5,level=2,slice=layers-1;
    const NSUInteger w=W>>level,h=H>>level,row=256,bytes=row*h;
    auto desc=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8 width:W height:H mipmapped:YES];
    desc.mipmapLevelCount=mips;
    desc.textureType=layers==1?MTLTextureType2D:MTLTextureType2DArray;
    desc.arrayLength=layers;
    desc.usage=MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead|MTLTextureUsagePixelFormatView;
    desc.storageMode=MTLStorageModePrivate;
    MTLSizeAndAlign need=[dev heapTextureSizeAndAlignWithDescriptor:desc];
    REQUIRE(need.size && need.align);
    id<MTLHeap> pool=nil;
    if(heap) {
        MTLHeapDescriptor *hd=[MTLHeapDescriptor new];
        hd.storageMode=MTLStorageModePrivate;
        hd.size=2*(need.size+need.align);
        pool=[dev newHeapWithDescriptor:hd];
        REQUIRE(pool);
    }
    auto makeTex=[&](){return heap ? [pool newTextureWithDescriptor:desc]:[dev newTextureWithDescriptor:desc];};
    auto src=makeTex(),dst=makeTex();
    REQUIRE(src && dst);
    auto mid=[src newTextureViewWithPixelFormat:src.pixelFormat textureType:MTLTextureType2D levels:NSMakeRange(1,3) slices:NSMakeRange(slice,1)];
    REQUIRE(mid&&mid.width==(W>>1)&&mid.mipmapLevelCount==3);
    auto dw=[mid newTextureViewWithPixelFormat:MTLPixelFormatDepth32Float textureType:MTLTextureType2D levels:NSMakeRange(1,1) slices:NSMakeRange(0,1)];
    auto sw=[mid newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8 textureType:MTLTextureType2D levels:NSMakeRange(1,1) slices:NSMakeRange(0,1)];
    REQUIRE(dw && sw && dw.width==w && sw.height==h);
    id<MTLBuffer> out=[dev newBufferWithLength:bytes*2 options:MTLResourceStorageModeShared];
    REQUIRE(out && out.contents);
    std::memset(out.contents,0xcd,bytes*2);
    auto cb=[queue commandBuffer];
    auto rp=[MTLRenderPassDescriptor renderPassDescriptor];
    rp.depthAttachment.texture=src;rp.depthAttachment.level=level;rp.depthAttachment.slice=slice;
    rp.depthAttachment.loadAction=MTLLoadActionClear;rp.depthAttachment.storeAction=MTLStoreActionStore;rp.depthAttachment.clearDepth=0.375;
    rp.stencilAttachment.texture=src;rp.stencilAttachment.level=level;rp.stencilAttachment.slice=slice;
    rp.stencilAttachment.loadAction=MTLLoadActionClear;rp.stencilAttachment.storeAction=MTLStoreActionStore;rp.stencilAttachment.clearStencil=0xa5;
    auto enc=[cb renderCommandEncoderWithDescriptor:rp];REQUIRE(enc);[enc endEncoding];
    REQUIRE(finish(cb));
    auto zero=MTLOriginMake(0,0,0);auto size=MTLSizeMake(w,h,1);
    for (int phase=0; phase<3;phase++) {
        cb=[queue commandBuffer];auto blit=[cb blitCommandEncoder];REQUIRE(blit);
        if(phase==1) {
            [blit copyFromTexture:src sourceSlice:slice sourceLevel:level sourceOrigin:zero sourceSize:size toTexture:dst destinationSlice:slice destinationLevel:level destinationOrigin:zero];
        }
        if(phase==2) {
            auto in=[dev newBufferWithLength:bytes*2 options:MTLResourceStorageModeShared];
            REQUIRE(in && in.contents);
            for(NSUInteger y=0;y<h;y++)for(NSUInteger x=0;x<w;x++) {
                ((float*)((uint8_t*)in.contents+y*row))[x]=0.625f;
                ((uint8_t*)in.contents)[bytes+y*row+x]=0x5a;
            }
            for(int i=0;i<2;i++) {
                MTLBlitOption opt=i?MTLBlitOptionStencilFromDepthStencil:MTLBlitOptionDepthFromDepthStencil;
                [blit copyFromBuffer:in sourceOffset:i*bytes sourceBytesPerRow:row sourceBytesPerImage:bytes sourceSize:size toTexture:dst destinationSlice:slice destinationLevel:level destinationOrigin:zero options:opt];
            }
        }
        std::memset(out.contents,0xcd,bytes*2);
        for(int i=0;i<2;i++) {
            MTLBlitOption opt=i?MTLBlitOptionStencilFromDepthStencil:MTLBlitOptionDepthFromDepthStencil;
            [blit copyFromTexture:phase?dst:src sourceSlice:slice sourceLevel:level sourceOrigin:zero sourceSize:size toBuffer:out destinationOffset:i*bytes destinationBytesPerRow:row destinationBytesPerImage:bytes options:opt];
        }
        [blit endEncoding]; REQUIRE(finish(cb));
        unsigned badDepth=0,badStencil=0;
        for(NSUInteger y=0;y<h;y++)for(NSUInteger x=0;x<w;x++) {
            if(((float*)((uint8_t*)out.contents+y*row))[x]!=(phase==2?0.625f:0.375f)) badDepth++;
            if(((uint8_t*)out.contents)[bytes+y*row+x]!=(phase==2?0x5a:0xa5))badStencil++;
        }
        std::printf("heap=%d layers=%lu level=2 phase=%d depth_bad=%u stencil_bad=%u\n",heap,(unsigned long)layers,phase,badDepth,badStencil);
        REQUIRE(!badDepth && !badStencil);
    }
    return true;
}
// Reproduce the private render target requested by Weather's VFX pool.
// The original single-level workaround rejected this descriptor outright.
static bool weatherTarget(id<MTLDevice> dev) {
    auto d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                               width:16 height:16 mipmapped:YES];
    d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    d.mipmapLevelCount = 4;
    id<MTLTexture> texture = [dev newTextureWithDescriptor:d];
    REQUIRE(texture && texture.mipmapLevelCount == 4 && texture.pixelFormat == d.pixelFormat);
    return true;
}

int main(){@autoreleasepool{
    setvbuf(stdout,nullptr,_IONBF,0);
    auto dev=MTLCreateSystemDefaultDevice();auto queue=[dev newCommandQueue];
    if(!queue || !weatherTarget(dev))return 2;
    for(int mode=0;mode<4;mode++) {
       @autoreleasepool{if(!run(dev,queue,(mode&1)!=0,(mode&2)?3:1))return 3;}
    }
    puts("PASS D32S8");return 0;
}}
