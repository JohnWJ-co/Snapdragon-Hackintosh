/* Clean-room Objective-C/OSObject backing for libx1ehv config objects.
 * Hypervisor.framework callers (including OrbStack Helper) release config objects returned by
 * hv_vm_config_create(), hv_vcpu_config_create(), and hv_gic_config_create() via os_release().
 * Wrapping config state in lightweight NSObject subclasses guarantees ABI-safe reference counting.
 */
#import <Foundation/Foundation.h>
#include <stdint.h>
#include <stddef.h>
#include "Hypervisor/Hypervisor.h"

struct x1e_vm_cfg_data {
    uint32_t ipa_bits;
    hv_ipa_granule_t granule;
    bool el2_enabled;
};

struct x1e_vcpu_cfg_data {
    uint32_t reserved;
};

struct x1e_gic_cfg_data {
    hv_ipa_t gicd_base;
    hv_ipa_t gicr_base;
    hv_ipa_t msi_base;
    uint32_t msi_intid_base;
    uint32_t msi_intid_count;
};

@interface X1EHvVmConfig : NSObject {
@public
    struct x1e_vm_cfg_data data;
}
@end
@implementation X1EHvVmConfig
@end

@interface X1EHvVcpuConfig : NSObject {
@public
    struct x1e_vcpu_cfg_data data;
}
@end
@implementation X1EHvVcpuConfig
@end

@interface X1EHvGicConfig : NSObject {
@public
    struct x1e_gic_cfg_data data;
}
@end
@implementation X1EHvGicConfig
@end

void *x1e_hv_objc_vm_cfg_create(void) {
    X1EHvVmConfig *o = [[X1EHvVmConfig alloc] init];
    if (!o) return NULL;
    o->data.ipa_bits = 39;
    o->data.granule = HV_IPA_GRANULE_4KB;
    o->data.el2_enabled = false;
    return (__bridge_retained void *)o;
}

struct x1e_vm_cfg_data *x1e_hv_objc_vm_cfg_data(void *obj) {
    if (!obj) return NULL;
    X1EHvVmConfig *o = (__bridge X1EHvVmConfig *)obj;
    return &o->data;
}

void x1e_hv_objc_release(void *obj) {
    if (!obj) return;
    CFRelease(obj);
}

void *x1e_hv_objc_vcpu_cfg_create(void) {
    X1EHvVcpuConfig *o = [[X1EHvVcpuConfig alloc] init];
    if (!o) return NULL;
    o->data.reserved = 0;
    return (__bridge_retained void *)o;
}

void *x1e_hv_objc_gic_cfg_create(void) {
    X1EHvGicConfig *o = [[X1EHvGicConfig alloc] init];
    if (!o) return NULL;
    return (__bridge_retained void *)o;
}

struct x1e_gic_cfg_data *x1e_hv_objc_gic_cfg_data(void *obj) {
    if (!obj) return NULL;
    X1EHvGicConfig *o = (__bridge X1EHvGicConfig *)obj;
    return &o->data;
}

/* hv_gic_state_t: a snapshot that callers read in two steps and then os_release(). */
extern size_t x1e_hv_gic_state_size(void);
extern bool x1e_hv_gic_state_save(void *buf);

@interface X1EHvGicState : NSObject {
@public
    NSMutableData *blob;
}
@end
@implementation X1EHvGicState
@end

hv_gic_state_t hv_gic_state_create(void) {
    X1EHvGicState *o = [[X1EHvGicState alloc] init];
    if (!o) return NULL;
    o->blob = [NSMutableData dataWithLength:x1e_hv_gic_state_size()];
    if (!o->blob || !x1e_hv_gic_state_save(o->blob.mutableBytes)) return NULL;
    return (hv_gic_state_t)(__bridge_retained void *)o;
}

hv_return_t hv_gic_state_get_size(hv_gic_state_t state, size_t *gic_state_size) {
    if (!state || !gic_state_size) return HV_BAD_ARGUMENT;
    *gic_state_size = ((__bridge X1EHvGicState *)(void *)state)->blob.length;
    return HV_SUCCESS;
}

hv_return_t hv_gic_state_get_data(hv_gic_state_t state, void *gic_state_data) {
    if (!state || !gic_state_data) return HV_BAD_ARGUMENT;
    NSData *d = ((__bridge X1EHvGicState *)(void *)state)->blob;
    memcpy(gic_state_data, d.bytes, d.length);
    return HV_SUCCESS;
}
