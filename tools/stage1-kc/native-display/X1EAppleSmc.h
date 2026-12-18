// SPDX-License-Identifier: MIT
// Clean-room minimal AppleSMC stand-in for X1E80100 bare-metal macOS 27.3.
// Handles type-0 (libSMC / PerfPowerServices) and type-1 (powerd) AppleSMCClient
// connections and 80/168-byte SMC struct calls for charge-limit keys
// ('CHLS', 'BSEC', 'BSCL', 'BSEI'), returning 0xb8 on cmd 8 (GET_KEY_FROM_INDEX)
// and 0x84 (kSMCKeyNotFound) for all other keys. Runtime-gated off by default.
#pragma once

#include "X1EAppleSmcProto.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/task.h>

extern "C" void proc_selfname(char *, int);

namespace x1e_smc {

struct SmcBatteryCallbacks {
    void (*readState)(uint8_t *chlsSoc, uint8_t *chlsFlags, bool *shipEnabled, bool *shipHeld);
    IOReturn (*writeChls)(uint8_t soc, uint8_t flags, const char *caller);
    IOReturn (*writeBscl)(uint8_t val, const char *caller);
};

struct SmcLogEntry {
    uint32_t seq;
    uint32_t key;
    uint8_t  cmd;
    uint8_t  smcResult;
    IOReturn ioStatus;
    char     caller[24];
};

static inline IOReturn toIoReturn(SmcIoStatus st)
{
    switch (st) {
        case SmcIoStatus::Success:       return kIOReturnSuccess;
        case SmcIoStatus::BadArgument:   return kIOReturnBadArgument;
        case SmcIoStatus::NotPrivileged: return kIOReturnNotPrivileged;
        case SmcIoStatus::NotWritable:   return kIOReturnNotWritable;
        case SmcIoStatus::Unsupported:
        default:                         return kIOReturnUnsupported;
    }
}

} // namespace x1e_smc

class AppleSMCFamily : public IOService {
    OSDeclareDefaultStructors(AppleSMCFamily)
};

class AppleSMC : public IOService {
    OSDeclareDefaultStructors(AppleSMC)
public:
    bool init(OSDictionary *dictionary = nullptr) override
    {
        if (!IOService::init(dictionary))
            return false;
        fLock = IOLockAlloc();
        if (!fLock)
            return false;
        memset(&fCallbacks, 0, sizeof(fCallbacks));
        memset(fLog, 0, sizeof(fLog));
        memset(fSeenUnknownKeys, 0, sizeof(fSeenUnknownKeys));
        fLogSeq = 0u;
        fUnknownCount = 0u;
        fRefusedClientCount = 0u;
        fLoggedKeyEnum = false;
        return true;
    }

    void free() override
    {
        if (fLock) {
            IOLockFree(fLock);
            fLock = nullptr;
        }
        IOService::free();
    }

    void setCallbacks(const x1e_smc::SmcBatteryCallbacks &callbacks)
    {
        if (fLock) IOLockLock(fLock);
        fCallbacks = callbacks;
        if (fLock) IOLockUnlock(fLock);
    }

    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           IOUserClient **handler) override;

    IOReturn handleStructCall(task_t task, const void *inBuf, size_t inSize,
                              void *outBuf, size_t outSize)
    {
        if (!inBuf || !outBuf || !x1e_smc::isValidStructSize(inSize, outSize))
            return kIOReturnBadArgument;

        char caller[24] = {};
        proc_selfname(caller, sizeof(caller));
        if (!caller[0])
            strlcpy(caller, "unknown", sizeof(caller));

        x1e_smc::SmcBatteryCallbacks cbs{};
        if (fLock) IOLockLock(fLock);
        cbs = fCallbacks;
        if (fLock) IOLockUnlock(fLock);

        x1e_smc::SmcState state{};
        if (cbs.readState)
            cbs.readState(&state.chlsSoc, &state.chlsFlags, &state.shipEnabled, &state.shipHeld);

        // 仅在写键命令时才检查管理员权限，避免给高频读/枚举路径增加开销。
        x1e_smc::SmcParam80 peek{};
        memcpy(&peek, inBuf, sizeof(peek));
        bool isAdmin = false;
        if (peek.data8 == x1e_smc::kCmdWriteKey) {
            isAdmin = (IOUserClient::clientHasPrivilege(
                reinterpret_cast<void *>(task ? task : current_task()),
                kIOClientPrivilegeAdministrator) == kIOReturnSuccess);
        }

        const x1e_smc::SmcCallPlan plan =
            x1e_smc::evaluateStructCall(inBuf, inSize, outBuf, outSize, state, isAdmin);
        IOReturn ioStatus = x1e_smc::toIoReturn(plan.ioStatus);

        if (ioStatus == kIOReturnSuccess) {
            if (plan.writeAction == x1e_smc::SmcWriteAction::WriteChls) {
                ioStatus = cbs.writeChls
                    ? cbs.writeChls(plan.writeChlsSoc, plan.writeChlsFlags, caller)
                    : kIOReturnNotReady;
                if (ioStatus == kIOReturnSuccess)
                    memcpy(outBuf, &plan.out, sizeof(plan.out));
            } else if (plan.writeAction == x1e_smc::SmcWriteAction::WriteBscl) {
                ioStatus = cbs.writeBscl
                    ? cbs.writeBscl(plan.writeBsclVal, caller)
                    : kIOReturnNotReady;
                if (ioStatus == kIOReturnSuccess)
                    memcpy(outBuf, &plan.out, sizeof(plan.out));
            }
        }

        recordCall(plan.key, plan.cmd, plan.smcResult, ioStatus, caller, plan.knownKey, plan.isKeyEnum);
        return ioStatus;
    }

private:
    void recordCall(uint32_t key, uint8_t cmd, uint8_t smcResult,
                    IOReturn ioStatus, const char *caller, bool knownKey, bool isKeyEnum)
    {
        bool logToConsole = knownKey;
        char fourcc[5] = {};
        x1e_smc::formatFourCC(key, fourcc);

        if (!fLock) return;
        IOLockLock(fLock);
        if (isKeyEnum) {
            if (!fLoggedKeyEnum) {
                fLoggedKeyEnum = true;
                logToConsole = true;
            }
        } else if (!knownKey) {
            bool seen = false;
            for (uint32_t i = 0; i < fUnknownCount; ++i) {
                if (fSeenUnknownKeys[i] == key) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                if (fUnknownCount < 16u)
                    fSeenUnknownKeys[fUnknownCount++] = key;
                logToConsole = true;
            }
        }
        if (logToConsole) {
            auto &entry = fLog[fLogSeq % 16u];
            entry.seq = ++fLogSeq;
            entry.key = key;
            entry.cmd = cmd;
            entry.smcResult = smcResult;
            entry.ioStatus = ioStatus;
            strlcpy(entry.caller, caller ? caller : "unknown", sizeof(entry.caller));

            char buf[1024] = {};
            size_t used = 0u;
            const uint32_t count = fLogSeq < 16u ? fLogSeq : 16u;
            const uint32_t first = fLogSeq - count;
            for (uint32_t i = 0; i < count && used < sizeof(buf); ++i) {
                const auto &item = fLog[(first + i) % 16u];
                char itemKey[5] = {};
                x1e_smc::formatFourCC(item.key, itemKey);
                const int n = snprintf(buf + used, sizeof(buf) - used,
                                       "%s#%u %s:'%s' cmd=%u smc=0x%02x io=0x%x",
                                       used ? "; " : "", item.seq, item.caller,
                                       itemKey, item.cmd, item.smcResult, item.ioStatus);
                if (n < 0) break;
                used += static_cast<size_t>(n) < sizeof(buf) - used
                    ? static_cast<size_t>(n) : sizeof(buf) - used - 1u;
            }
            setProperty("X1EAppleSmcLog", buf);
        }
        IOLockUnlock(fLock);

        if (logToConsole) {
            IOLog("X1EAppleSmc: caller=%s key='%s' cmd=%u smc=0x%02x io=0x%x\n",
                  caller ? caller : "unknown", fourcc, cmd, smcResult, ioStatus);
        }
    }

    IOLock *fLock = nullptr;
    x1e_smc::SmcBatteryCallbacks fCallbacks{};
    x1e_smc::SmcLogEntry fLog[16]{};
    uint32_t fLogSeq = 0u;
    uint32_t fSeenUnknownKeys[16]{};
    uint32_t fUnknownCount = 0u;
    uint32_t fRefusedClientCount = 0u;
    bool     fLoggedKeyEnum = false;
};

class AppleSMCClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleSMCClient)
public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type,
                      OSDictionary *properties) override
    {
        if (!IOUserClient::initWithTask(owningTask, securityID, type, properties))
            return false;
        fTask = owningTask;
        return true;
    }

    bool start(IOService *provider) override
    {
        if (!IOUserClient::start(provider))
            return false;
        fOwner = OSDynamicCast(AppleSMC, provider);
        return fOwner != nullptr;
    }

    IOReturn clientClose() override
    {
        terminate();
        return kIOReturnSuccess;
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch, OSObject *target,
                            void *reference) override
    {
        (void)dispatch;
        (void)target;
        (void)reference;
        if (selector == 0u || selector == 1u)
            return kIOReturnSuccess;
        if (selector == 2u) {
            if (!fOwner || !args)
                return kIOReturnBadArgument;
            return fOwner->handleStructCall(fTask,
                                            args->structureInput, args->structureInputSize,
                                            args->structureOutput, args->structureOutputSize);
        }
        return kIOReturnUnsupported;
    }

private:
    task_t    fTask  = TASK_NULL;
    AppleSMC *fOwner = nullptr;
};

OSDefineMetaClassAndStructors(AppleSMCFamily, IOService)
OSDefineMetaClassAndStructors(AppleSMC, IOService)
OSDefineMetaClassAndStructors(AppleSMCClient, IOUserClient)

inline IOReturn AppleSMC::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                        OSDictionary *properties, IOUserClient **handler)
{
    if (!handler)
        return kIOReturnBadArgument;
    *handler = nullptr;
    if (!x1e_smc::isValidClientType(type)) {
        char caller[24] = {};
        proc_selfname(caller, sizeof(caller));
        if (fLock) {
            IOLockLock(fLock);
            fRefusedClientCount++;
            setProperty("X1EAppleSmcRefusedClients", static_cast<unsigned long long>(fRefusedClientCount), 32u);
            IOLockUnlock(fLock);
        }
        IOLog("X1EAppleSmc: refused unsupported client type=%u caller=%s\n",
              static_cast<unsigned int>(type), caller[0] ? caller : "unknown");
        return kIOReturnUnsupported;
    }

    AppleSMCClient *client = OSTypeAlloc(AppleSMCClient);
    if (!client)
        return kIOReturnNoMemory;
    if (!client->initWithTask(owningTask, securityID, type, properties)) {
        client->release();
        return kIOReturnError;
    }
    if (!client->attach(this)) {
        client->release();
        return kIOReturnError;
    }
    if (!client->start(this)) {
        client->detach(this);
        client->release();
        return kIOReturnError;
    }
    *handler = client;
    return kIOReturnSuccess;
}

inline IOReturn AppleSMC::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                        IOUserClient **handler)
{
    return newUserClient(owningTask, securityID, type, nullptr, handler);
}
