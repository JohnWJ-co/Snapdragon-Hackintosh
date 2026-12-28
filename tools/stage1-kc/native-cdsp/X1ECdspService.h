/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1ECdspService.h: IOKit IOService (X1ECdspNpu) & IOUserClient (X1ECdspUserClient)
 * for Qualcomm X1E80100 Hexagon CDSP (0x32300000, 45 TOPS NPU) FastRPC.
 */
#pragma once

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/libkern.h>
#include <stdint.h>

#include "X1ECdspAbi.h"
#include "X1ECdspSmmu.h"
#include "X1ECdspSleep.h"

class X1ECdspNpu : public IOService {
    OSDeclareDefaultStructors(X1ECdspNpu)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn setPowerState(unsigned long state, IOService *device) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           IOUserClient **handler) override;
};

class X1ECdspUserClient : public IOUserClient {
    OSDeclareDefaultStructors(X1ECdspUserClient)
public:
    static constexpr uint32_t kMaxClientBufs = 256u;
    static constexpr uint32_t kCtrlSlotCount = 8u;
    static constexpr uint32_t kCtrlSlotBytes = 128u * 1024u;
    static constexpr uint32_t kCtrlDmaBytes  = kCtrlSlotCount * kCtrlSlotBytes;

    struct ClientBuf {
        bool                 inUse;
        bool                 imported;
        bool                 readOnly;
        bool                 cleanSynced;
        uint32_t             memFlags;
        uint32_t             bufId;
        uint32_t             cpuToken;
        uint64_t             reqBytes;
        uint64_t             alignedBytes;
        uint64_t             dspIova;
        IOMemoryDescriptor  *md;
        OSObject            *retainedSurf;
    };

    bool initWithTask(task_t owningTask, void *securityID, UInt32 type,
                      OSDictionary *properties) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn clientClose() override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
                                 IOMemoryDescriptor **memory) override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) override;

private:
    IOReturn handleGetInfo(IOExternalMethodArguments *args);
    IOReturn handleInitAttach(IOExternalMethodArguments *args);
    IOReturn handleInitCreate(IOExternalMethodArguments *args);
    IOReturn handleBufAlloc(IOExternalMethodArguments *args);
    IOReturn handleBufImport(IOExternalMethodArguments *args);
    IOReturn handleBufFree(IOExternalMethodArguments *args);
    IOReturn handleInvoke(IOExternalMethodArguments *args);
    IOReturn handlePerfVote(IOExternalMethodArguments *args);
    IOReturn handleAneDequeue(IOExternalMethodArguments *args);
    IOReturn handleAneComplete(IOExternalMethodArguments *args);
    IOReturn handleSurfaceRW(IOExternalMethodArguments *args);

    friend class X1ECdspNpu;
    void cleanupClient();
    bool releaseResources();
    void detachWorker();
    static void deferredCleanup(void *context, wait_result_t);
    bool hasUnconfirmedDma() const;
    int acquireCtrlSlot(uint8_t **outVa, uint64_t *outIova);
    void releaseCtrlSlot(int slotIdx);
    ClientBuf *allocBufSlotLocked();
    ClientBuf *findBufLocked(uint32_t bufId);
    ClientBuf *findBufByTokenLocked(uint32_t token);
    void releaseBufLocked(ClientBuf *buf);

    task_t                 fTask         = TASK_NULL;
    IOLock                *fLock         = nullptr;
    ClientBuf             *fBufs         = nullptr;
    uint32_t               fNextBufId    = 1u;
    uint32_t               fNextCpuToken = 0x4E500001u;
    uint64_t               fMappedBytes  = 0ULL;
    uint32_t               fCtrlSlotMask = 0u;
    uint32_t               fPinned[kCtrlSlotCount][X1E_CDSP_MAX_INVOKE_ARGS]{};
    x1e_cdsp::Gate         fMethods{};
    bool                   fClosing = false;
    bool                   fListenerBusy = false;
    int                    fListenerCtrl = -1;
    int                    fListenerRpc = -1;
    X1ECdspPackLayout      fListenerLayout{};
    X1ECdspInvokeIn        fListenerRequest{};

    x1e_cdsp_smmu::CdspSmmuContext fSmmu{};
    IOBufferMemoryDescriptor *fCtrlMd    = nullptr;
    uint8_t                  *fCtrlVa    = nullptr;
    uint64_t                  fCtrlIova  = 0ULL;
    uint64_t                  fCtrlAligned = 0ULL;

    IOMemoryDescriptor       *fShellMd   = nullptr;
    uint64_t                  fShellIova = 0ULL;
    uint64_t                  fShellAligned = 0ULL;
    bool                      fShellRo   = true;

    IOBufferMemoryDescriptor *fInitMd    = nullptr;
    uint64_t                  fInitIova  = 0ULL;
    uint64_t                  fInitAligned = 0ULL;

    bool                      fHasPd     = false;
    uint32_t                  fPdMode    = 0u;
    int32_t                   fClientId  = 0;
    bool                      fPerfVoted = false;
    bool                      fIsAneWorker = false;
    bool                      fWorkerClosed = false;
};

/*
 * 净室 H11ANEIn / ANEDriver IORegistry Nub 与通用 ANE UserClient 隧道：
 * 同时发布 ANEDriver（驱动入口）与 H11ANEIn（硬件节点），并将 UserClient 请求
 * 同步转发至用户态 x1e-npud worker 处理（支持同步与 sendAsyncResult64 通知）。
 */
class ANEDriver : public IOService {
    OSDeclareDefaultStructors(ANEDriver)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           IOUserClient **handler) override;
};
class H11ANEIn : public IOService {
    OSDeclareDefaultStructors(H11ANEIn)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           IOUserClient **handler) override;
};

class H11ANEInUserClient : public IOUserClient {
    OSDeclareDefaultStructors(H11ANEInUserClient)
public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type,
                      OSDictionary *properties) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn clientClose() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) override;

private:
    task_t   fTask = TASK_NULL;
    UInt32   fType = 0u;
    uint64_t fFrameDoneFunc   = 0ULL;
    uint64_t fFrameDoneRefcon = 0ULL;
};

/*
 * ANEServices 以 usage type 1 打开的“直通”客户端。行为与 H11ANEInUserClient 完全相同，
 * 只是类名不同：沙盒化的系统进程（如 mediaanalysisd，即 VisionKit / 预览“实况文本”的后端）
 * 的 com.apple.security.temporary-exception.iokit-user-client-class 只放行
 * H11ANEInDirectPathClient，沙盒按 UserClient 对象的类名判定 iokit-open-user-client。
 */
class H11ANEInDirectPathClient : public H11ANEInUserClient {
    OSDeclareDefaultStructors(H11ANEInDirectPathClient)
};
