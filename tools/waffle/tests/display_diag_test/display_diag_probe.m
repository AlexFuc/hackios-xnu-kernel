/* SPDX-License-Identifier: MIT
 * Independent test-only fixed synthetic offscreen render/readback prototype.
 * References existing metal-format94-native.m and metal_reflection_test.m.
 * No access to camera, microphone, screen, accounts, network, or arbitrary files.
 * NOTE: AnnibaleMetalDevice initialization itself can synchronize normal guest
 * preferences. Do not run without explicit approved test deployment/guest writes.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurfaceRef.h>
#import <objc/message.h>
#import <objc/runtime.h>
#import <dispatch/dispatch.h>
#import <CommonCrypto/CommonDigest.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <grp.h>
#include "pattern_palette.h"
#if defined(WDP_SYNTAX_ONLY)
static const unsigned char wdp_metallib[]={0};
static const size_t wdp_metallib_size=0;
#else
#include "display_diag_metallib.inc"
#endif
static const uint32_t sentinel=0xa5a5a5a5u;

static int fail(const char *reason){printf("wdp1 stop=%s\n",reason);fflush(stdout);return 1;}
static void digest(const uint32_t *pixels,unsigned count,char text[65]){
    unsigned char d[CC_SHA256_DIGEST_LENGTH];(void)CC_SHA256(pixels,(CC_LONG)(count*sizeof(uint32_t)),d);
    for(unsigned i=0;i<sizeof(d);i++)(void)snprintf(text+i*2,3,"%02x",d[i]);text[64]='\0';
}
static uint32_t bgra(const uint8_t c[3]){return (uint32_t)c[2]|((uint32_t)c[1]<<8)|((uint32_t)c[0]<<16)|0xff000000u;}
static void chart(uint32_t *dst,bool phaseB){
    for(unsigned y=0;y<WDP_H;y++)for(unsigned x=0;x<WDP_W;x++)dst[y*WDP_W+x]=bgra(phaseB?wdp_palette_B[y/8][x/8]:wdp_palette_A[y/8][x/8]);
}
static bool black_pixel(uint32_t v,bool l10r){return l10r?(v&0x3fffffffu)==0:(v&0xffffffu)==0;}
static bool other_expected(uint32_t got,const uint32_t *expect,unsigned count,unsigned this_pixel){
    // Only for mismatched pixels; a matching different synthetic texel is a diagnostic candidate, not cause.
    if(count==WDP_W*WDP_H){for(unsigned y=0;y<12;y++)for(unsigned x=0;x<8;x++){unsigned k=y*8*WDP_W+x*8;if(got==expect[k]&&got!=expect[this_pixel])return true;}}else{for(unsigned k=0;k<count;k++)if(k!=this_pixel&&got==expect[k])return true;}return false;
}
static int report_pixels(const char *name,const uint32_t *expect,const uint32_t *got,const uint32_t *previous,unsigned w,unsigned h,bool l10r){
    unsigned n=w*h,bad=0,black=0,unwritten=0,stale=0,wrong=0,minx=w,miny=h,maxx=0,maxy=0;
    for(unsigned i=0;i<n;i++)if(got[i]!=expect[i]){
        unsigned x=i%w,y=i/w;bad++;black+=black_pixel(got[i],l10r);unwritten+=got[i]==sentinel;
        stale+=previous&&got[i]==previous[i];wrong+=other_expected(got[i],expect,n,i);
        if(x<minx)minx=x;if(y<miny)miny=y;if(x+1>maxx)maxx=x+1;if(y+1>maxy)maxy=y+1;
    }
    char e[65],g[65],box[48];digest(expect,n,e);digest(got,n,g);
    if(bad)(void)snprintf(box,sizeof(box),"%u,%u,%u,%u",minx,miny,maxx,maxy);else strcpy(box,"none");
    printf("wdp1 case=%s pixels=%u mismatch=%u black=%u sentinel=%u stale=%u wrong=%u bbox=%s\n",name,n,bad,black,unwritten,stale,wrong,box);
    printf("wdp1 expected=%s sha256=%s\n",name,e);
    printf("wdp1 actual=%s sha256=%s\n",name,g);
    return bad?1:0;
}
static id<MTLTexture> texture(id<MTLDevice> d,MTLPixelFormat fmt,unsigned w,unsigned h,MTLTextureUsage use){
    MTLTextureDescriptor *desc=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    desc.storageMode=MTLStorageModeShared;desc.usage=use;return [d newTextureWithDescriptor:desc];
}
static id<MTLRenderPipelineState> pipeline_state(id<MTLDevice> d,id<MTLLibrary> lib,MTLPixelFormat fmt){
    MTLRenderPipelineDescriptor *desc=[MTLRenderPipelineDescriptor new];
    desc.vertexFunction=[lib newFunctionWithName:@"display_diag_full"];desc.fragmentFunction=[lib newFunctionWithName:@"display_diag_read"];
    if(!desc.vertexFunction||!desc.fragmentFunction)return nil;desc.colorAttachments[0].pixelFormat=fmt;
    NSError *error=nil;return [d newRenderPipelineStateWithDescriptor:desc error:&error];
}
static int render(id<MTLDevice> d,id<MTLCommandQueue> queue,id<MTLRenderPipelineState> pipeline,id<MTLTexture> source,MTLPixelFormat fmt,const uint32_t *expect,const uint32_t *previous,unsigned w,unsigned h,const char *name){
    if(source&&!pipeline)return fail("pipeline_missing");
    id<MTLTexture> output=texture(d,fmt,w,h,MTLTextureUsageRenderTarget);if(!output)return fail("target_unavailable");
    MTLRenderPassDescriptor *pass=[MTLRenderPassDescriptor renderPassDescriptor];pass.colorAttachments[0].texture=output;
    pass.colorAttachments[0].loadAction=MTLLoadActionClear;pass.colorAttachments[0].storeAction=MTLStoreActionStore;
    pass.colorAttachments[0].clearColor=source?MTLClearColorMake(0,0,0,1):MTLClearColorMake(48.0/255,88.0/255,128.0/255,1);
    id<MTLCommandBuffer> cb=[queue commandBuffer];if(!cb)return fail("command_buffer_unavailable");
    id<MTLRenderCommandEncoder> enc=[cb renderCommandEncoderWithDescriptor:pass];if(!enc)return fail("encoder_unavailable");
    if(source){[enc setRenderPipelineState:pipeline];[enc setFragmentTexture:source atIndex:0];[enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];}
    [enc endEncoding];dispatch_semaphore_t completed=dispatch_semaphore_create(0);[cb addCompletedHandler:^(__unused id<MTLCommandBuffer> b){dispatch_semaphore_signal(completed);}];[cb commit];
    if(dispatch_semaphore_wait(completed,dispatch_time(DISPATCH_TIME_NOW,8LL*NSEC_PER_SEC))!=0){
        // Do not wait indefinitely, submit another command or read an unfinished target.
        // Exit without Objective-C teardown; OS cleanup still occurs, hence an actual timeout is a safety stop, never a replay.
        printf("wdp1 stop=completion_timeout\n");fflush(stdout);_Exit(124);
    }
    if(cb.status!=MTLCommandBufferStatusCompleted)return fail("command_status_not_completed");
    unsigned n=w*h;uint32_t *got=malloc((size_t)n*sizeof(*got));if(!got)return fail("allocation");for(unsigned i=0;i<n;i++)got[i]=sentinel;
    // getBytes is void in this driver: sentinel plus full byte comparison rejects an unfilled/error path.
    [output getBytes:got bytesPerRow:w*4 fromRegion:MTLRegionMake2D(0,0,w,h) mipmapLevel:0];
    int rc=report_pixels(name,expect,got,previous,w,h,fmt==MTLPixelFormatBGR10A2Unorm);free(got);return rc;
}
static id<MTLDevice> known_device(void){
#if defined(WDP_NATIVE_REFERENCE)
    id<MTLDevice> d=MTLCreateSystemDefaultDevice();if(d)puts("wdp1 backend=native_reference");return d;
#else
    // Existing metal_reflection_test.m direct fixed driver path, no arbitrary path or fallback.
    if(!dlopen("/annibale/lib/libannibalemetal.dylib",RTLD_NOW|RTLD_LOCAL))return nil;
    Class cls=objc_getClass("AnnibaleMetalDevice");SEL init=sel_registerName("initWithAcceleratorPort:");
    if(!cls||![cls instancesRespondToSelector:init])return nil;
    id<MTLDevice> d=((id(*)(id,SEL,uint32_t))objc_msgSend)([cls alloc],init,0);if(!d)return nil;
    void *air=dlopen("/annibale/lib/libannibaleair.dylib",RTLD_NOW|RTLD_NOLOAD);
    const char *(*name)(void *)=air?dlsym(air,"rwa_device_name"):NULL;SEL mesa=sel_registerName("mesaDevice");
    if(!name||![d respondsToSelector:mesa])return nil;
    const char *s=name(((void *(*)(id,SEL))objc_msgSend)(d,mesa));
    if(!s||strstr(s,"softpipe")||strstr(s,"llvmpipe")||!(strstr(s,"FD750")||strstr(s,"fd750")||strstr(s,"Adreno 750")||strstr(s,"Adreno (TM) 750")||strstr(s,"a750")))return nil;
    puts("wdp1 backend=waffle_fd750 uid=501");return d;
#endif
}
int main(int argc,const char *argv[]){
    (void)argv;if(argc!=1)return fail("no_arguments_allowed");setvbuf(stdout,NULL,_IONBF,0);
    @autoreleasepool {
        if(!wdp_metallib_size){puts("wdp1 stop=metallib_not_built");return 77;}
#if !defined(WDP_NATIVE_REFERENCE)
        // The existing waffle_probe sensors drops to mobile uid/gid 501. Test the app-side GPU as the same principal, never root.
        if(geteuid()==0&&(setgroups(0,NULL)!=0||setgid(501)!=0||setuid(501)!=0)){puts("wdp1 stop=uid_501_unavailable");return 77;}
        if(getuid()!=501||geteuid()!=501||getgid()!=501||getegid()!=501){puts("wdp1 stop=uid_501_unavailable");return 77;}
#endif
        id<MTLDevice> d=known_device();if(!d){puts("wdp1 stop=unsupported_backend");return 77;}
        dispatch_data_t data=dispatch_data_create(wdp_metallib,wdp_metallib_size,NULL,DISPATCH_DATA_DESTRUCTOR_DEFAULT);if(!data)return fail("metallib_data");
        NSError *error=nil;id<MTLLibrary> lib=[d newLibraryWithData:data error:&error];if(!lib)return fail("metallib_unavailable");
        id<MTLCommandQueue> q=[d newCommandQueue];if(!q)return fail("queue_unavailable");
        id<MTLRenderPipelineState> p8=pipeline_state(d,lib,MTLPixelFormatBGRA8Unorm);if(!p8)return fail("bgra_pipeline");
        uint32_t phaseA[WDP_W*WDP_H],phaseB[WDP_W*WDP_H],clear[WDP_W*WDP_H];chart(phaseA,false);chart(phaseB,true);
        for(unsigned i=0;i<WDP_W*WDP_H;i++)clear[i]=0xff305880u;
        if(render(d,q,nil,nil,MTLPixelFormatBGRA8Unorm,clear,NULL,WDP_W,WDP_H,"clear"))return 1;
        id<MTLTexture> ordinary=texture(d,MTLPixelFormatBGRA8Unorm,WDP_W,WDP_H,MTLTextureUsageShaderRead);if(!ordinary)return fail("ordinary_texture");
        [ordinary replaceRegion:MTLRegionMake2D(0,0,WDP_W,WDP_H) mipmapLevel:0 withBytes:phaseA bytesPerRow:WDP_W*4];
        if(render(d,q,p8,ordinary,MTLPixelFormatBGRA8Unorm,phaseA,NULL,WDP_W,WDP_H,"bgra_A"))return 1;
        // Same exact texture overwritten only after confirmed prior GPU completion; reveals stale upload/texture reuse.
        [ordinary replaceRegion:MTLRegionMake2D(0,0,WDP_W,WDP_H) mipmapLevel:0 withBytes:phaseB bytesPerRow:WDP_W*4];
        if(render(d,q,p8,ordinary,MTLPixelFormatBGRA8Unorm,phaseB,phaseA,WDP_W,WDP_H,"bgra_B"))return 1;
        MTLPixelFormat fmt=MTLPixelFormatBGR10A2Unorm;id<MTLRenderPipelineState> p10=pipeline_state(d,lib,fmt);if(!p10)return fail("l10r_pipeline");
        id<MTLTexture> t10=texture(d,fmt,4,2,MTLTextureUsageShaderRead);if(!t10)return fail("l10r_regular_texture");
        [t10 replaceRegion:MTLRegionMake2D(0,0,4,2) mipmapLevel:0 withBytes:wdp_l10r bytesPerRow:16];if(render(d,q,p10,t10,fmt,wdp_l10r,NULL,4,2,"l10r_regular"))return 1;
        MTLTextureDescriptor *desc=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:4 height:2 mipmapped:NO];desc.storageMode=MTLStorageModeShared;desc.usage=MTLTextureUsageShaderRead;
        NSUInteger al=[d minimumLinearTextureAlignmentForPixelFormat:fmt];if(!al||al>4096)return fail("l10r_buffer_alignment");NSUInteger row=((16+al-1)/al)*al;
        id<MTLBuffer> buf=[d newBufferWithLength:row*2 options:MTLResourceStorageModeShared];if(!buf||!buf.contents)return fail("l10r_buffer");
        memcpy(buf.contents,wdp_l10r,16);memcpy((uint8_t*)buf.contents+row,wdp_l10r+4,16);id<MTLTexture> backed=[buf newTextureWithDescriptor:desc offset:0 bytesPerRow:row];
        if(!backed)return fail("l10r_buffer_texture");if(render(d,q,p10,backed,fmt,wdp_l10r,NULL,4,2,"l10r_buffer"))return 1;
        NSDictionary *props=@{(id)kIOSurfaceWidth:@4,(id)kIOSurfaceHeight:@2,(id)kIOSurfaceBytesPerElement:@4,(id)kIOSurfaceBytesPerRow:@256,(id)kIOSurfaceAllocSize:@512,(id)kIOSurfacePixelFormat:@(0x6c313072u)};
        IOSurfaceRef sf=IOSurfaceCreate((__bridge CFDictionaryRef)props);if(!sf)return fail("l10r_surface");
        if(IOSurfaceLock(sf,0,NULL)!=KERN_SUCCESS){CFRelease(sf);return fail("surface_lock");}
        void *base=IOSurfaceGetBaseAddress(sf);size_t stride=IOSurfaceGetBytesPerRow(sf);size_t alloc=IOSurfaceGetAllocSize(sf);
        if(!base||stride<16||stride>alloc||alloc-stride<16){(void)IOSurfaceUnlock(sf,0,NULL);CFRelease(sf);return fail("surface_bounds");}
        memcpy(base,wdp_l10r,16);memcpy((uint8_t*)base+stride,wdp_l10r+4,16);
        if(IOSurfaceUnlock(sf,0,NULL)!=KERN_SUCCESS){CFRelease(sf);return fail("surface_unlock");}
        id<MTLTexture> imported=[d newTextureWithDescriptor:desc iosurface:sf plane:0];if(!imported){CFRelease(sf);return fail("l10r_surface_import");}
        int rc=render(d,q,p10,imported,fmt,wdp_l10r,NULL,4,2,"l10r_surface");CFRelease(sf);if(rc)return rc;
        puts("wdp1 complete=6");return 0;
    }
}