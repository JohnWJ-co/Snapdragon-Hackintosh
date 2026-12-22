// SPDX-License-Identifier: MIT
// Clean-room X1E80100 ADSP GLINK PMIC Battery Manager (qcom_battmgr sc8280xp/x1e80100 protocol)
// and native macOS AppleSmartBattery (IOPMPowerSource) publisher.
#pragma once

#include <stdint.h>
#include <stddef.h>
#include "X1EBatteryPolicy.h"
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include "X1EAdspSurvey.h"
#include "X1EUcsi.h"
#include "QcomGlink.h"

namespace x1e_batt {

static constexpr uint64_t kIpccPhys         = 0x00408000ULL;
static constexpr uint32_t kIpccSize         = 0x00001000u;
static constexpr uint32_t kIpccSendOff      = 0x0Cu;
static constexpr uint32_t kIpccRecvIdOff    = 0x10u;
static constexpr uint32_t kIpccRecvClearOff = 0x1Cu;
static constexpr uint32_t kIpccNone         = 0xFFFFFFFFu;
static constexpr uint32_t kIpccLpassGlink   = (3u << 16) | 0u; // client=3 (LPASS), signal=0 (GLINK)

static constexpr uint32_t kOwnerBattmgr     = 32778u; // 0x800a
static constexpr uint32_t kOwnerUcsi        = 32779u; // 0x800b (PMIC GLINK UCSI)
static constexpr uint32_t kOwnerAltmode     = 32780u; // 0x800c (PMIC GLINK Type-C PAN)
static constexpr uint32_t kTypeReqResp      = 1u;
static constexpr uint32_t kTypeNotify       = 2u;
static constexpr uint32_t kOpBatStatus      = 0x1u;
static constexpr uint32_t kOpReqNotif       = 0x4u;
static constexpr uint32_t kOpNotif          = 0x7u;
static constexpr uint32_t kOpBatInfo        = 0x9u;
static constexpr uint32_t kOpDischargeTime  = 0xCu;
static constexpr uint32_t kOpChargeTime     = 0xDu;
static constexpr uint32_t kOpChargeLimit    = 0x48u;
static constexpr uint32_t kNotifBatStatus   = 0x80u;
static constexpr uint32_t kNotifBatInfo     = 0x81u;
static constexpr uint32_t kNotifChargeState = 0x83u;
static constexpr uint32_t kNominalVoltageMv = 7720u;
static constexpr uint32_t kOpUcsiRead       = 0x11u;
static constexpr uint32_t kOpUcsiWrite      = 0x12u;
static constexpr uint32_t kOpUcsiNotify     = 0x13u;
static constexpr uint32_t kOpPanCmd         = 0x15u;
static constexpr uint32_t kOpPanNotif       = 0x16u;
static constexpr uint32_t kPanCmdEnable     = 0x10u;
static constexpr uint32_t kPanCmdAck        = 0x11u;

struct __attribute__((packed)) PanCmdReq {
    uint32_t owner;
    uint32_t type;
    uint32_t opcode;
    uint32_t cmd;
    uint32_t arg;
    uint32_t rsv;
};
static_assert(sizeof(PanCmdReq) == 24u, "PMIC GLINK PAN cmd must be 24 bytes");

struct __attribute__((packed)) UcsiWriteReq {
    uint32_t owner;
    uint32_t type;
    uint32_t opcode;
    uint8_t  buf[48];
    uint32_t reserved;
};
static_assert(sizeof(UcsiWriteReq) == 64u, "PMIC GLINK UCSI write must be 64 bytes");

struct __attribute__((packed)) PanNotifMsg {
    uint32_t owner;
    uint32_t type;
    uint32_t opcode;
    uint8_t  port;
    uint8_t  orientation;
    uint8_t  mux;
    uint8_t  reserved;
    uint16_t vid;
    uint16_t svid;
    uint32_t flags;
    uint32_t ext[2];
};
static_assert(sizeof(PanNotifMsg) == 32u, "PMIC GLINK PAN notify must be 32 bytes");

struct PanRawLog {
    uint32_t seq;
    uint32_t len;
    uint32_t opcode;
    uint8_t  payload[12];
};

struct TypecPortSnap {
    bool     valid;
    uint8_t  orientation;
    uint8_t  mux;
    uint8_t  pinAssign;
    uint8_t  extByte;
    bool     hpd;
    bool     irqHpd;
    uint16_t vid;
    uint16_t svid;
    uint16_t svidPayload;
    uint32_t events;
};

struct TypecPanSnap {
    uint32_t rxTotal;
    uint32_t lastOpcode;
    uint32_t lastLen;
    uint32_t acksSent;
    bool     enableSent;
    uint32_t pendingAckMask;
    uint64_t panReplyDeadline;
    uint64_t panRefreshDeadline;
    uint64_t panRestartDeadline;
    TypecPortSnap ports[3];
    PanRawLog log[8];
    uint32_t logHead;
    uint32_t logCount;
    UcsiSession ucsi;
};

struct __attribute__((packed)) PmicGlinkHdr {
    uint32_t owner;
    uint32_t type;
    uint32_t opcode;
};

struct __attribute__((packed)) BattUpdateReq {
    PmicGlinkHdr hdr;
    uint32_t battery_id;
};

struct __attribute__((packed)) BattNotificationReq {
    PmicGlinkHdr hdr;
    uint32_t battery_id;
    uint32_t power_state;
    uint32_t low_capacity;
    uint32_t high_capacity;
};
static_assert(sizeof(BattNotificationReq) == 28u, "battery notification request must be 28 bytes");

struct __attribute__((packed)) BattTimeReq {
    PmicGlinkHdr hdr;
    uint32_t battery_id;
    uint32_t value;
    uint32_t reserved;
};
static_assert(sizeof(BattTimeReq) == 24u, "battery time request must be 24 bytes");

struct __attribute__((packed)) BattChargeLimitReq {
    PmicGlinkHdr hdr;
    uint32_t enable;
    uint32_t target_soc;
    uint32_t delta_soc;
};
static_assert(sizeof(BattChargeLimitReq) == 24u, "battery charge limit request must be 24 bytes");

struct __attribute__((packed)) BattInfoPayload {
    uint32_t power_unit;          // 0=mWh, 1=mAh
    uint32_t design_capacity;
    uint32_t last_full_capacity;
    uint32_t battery_tech;
    uint32_t design_voltage;      // mV
    uint32_t capacity_low;
    uint32_t capacity_warning;
    uint32_t cycle_count;
    uint32_t accuracy;
    uint32_t max_sample_time_ms;
    uint32_t min_sample_time_ms;
    uint32_t max_average_interval_ms;
    uint32_t min_average_interval_ms;
    uint32_t capacity_granularity1;
    uint32_t capacity_granularity2;
    uint32_t swappable;
    uint32_t capabilities;
    char model_number[128];
    char serial_number[128];
    char battery_type[128];
    char oem_info[128];
    char battery_chemistry[4];
    char uid[128];
    uint32_t critical_bias;
    uint8_t day;
    uint8_t month;
    uint16_t year;
    uint32_t battery_id;
};
static_assert(sizeof(BattInfoPayload) == 724u, "X1E battery info payload must be 724 bytes");

struct __attribute__((packed)) BattStatusPayload {
    uint32_t battery_state;       // BIT(0)=discharging, BIT(1)=charging, BIT(2)=critical
    uint32_t capacity;            // mWh or mAh
    uint32_t rate;                // signed mW or mA carried in a 32-bit wire field
    uint32_t battery_voltage;     // mV
    uint32_t power_state;         // BIT(0)=online, BIT(1)=discharging, BIT(2)=charging
    uint32_t charging_source;     // 1=AC, 2=USB, 3=Wireless
    uint32_t temperature;         // tenths of Kelvin
};

struct BattSnapshot {
    bool infoValid;
    bool statusValid;
    uint32_t powerUnit;
    uint32_t designCap;
    uint32_t fullCap;
    uint32_t designMv;
    uint32_t cycleCount;
    uint32_t batState;
    uint32_t curCap;
    uint32_t rate;
    uint32_t voltageMv;
    uint32_t powerState;
    uint32_t chgSource;
    uint32_t tempDeciK;
    char model[129];
    char serialNumber[129];
    char batteryType[129];
    char manufacturer[129];
    char chemistry[5];
    char uid[129];
    char stableSerial[320];
    uint8_t manufactureDay;
    uint8_t manufactureMonth;
    uint16_t manufactureYear;
    uint16_t manufactureDate;
    x1e_batt_policy::Estimate times;
    int percent;
    bool external;
    bool charging;
    bool full;
    int amperageMa;
    uint32_t rxCount;
    uint32_t infoRxCount;
    uint32_t statusRxCount;
    uint32_t invalidInfoCount;
    uint32_t notificationCount;
    uint32_t notificationAckCount;
    uint32_t timeRxCount;
    uint32_t desiredStop;
    uint32_t desiredResume;
    uint32_t appliedStop;
    uint32_t appliedResume;
    uint32_t limitAckCount;
    bool limitPending;
    bool limitHeld;
};

static inline uint32_t capacityMah(uint32_t value, uint32_t powerUnit)
{
    return powerUnit == 0u
        ? static_cast<uint32_t>((static_cast<uint64_t>(value) * 1000ULL) / kNominalVoltageMv)
        : value;
}

static inline bool dictionarySetNumber(OSDictionary *dictionary, const char *key, int64_t value, unsigned bits = 32u)
{
    if (!dictionary || !key) return false;
    OSNumber *number = OSNumber::withNumber(static_cast<unsigned long long>(value), bits);
    const bool ok = number && dictionary->setObject(key, number);
    OSSafeReleaseNULL(number);
    return ok;
}

static inline bool dictionarySetString(OSDictionary *dictionary, const char *key, const char *value)
{
    if (!dictionary || !key || !value) return false;
    OSString *string = OSString::withCString(value);
    const bool ok = string && dictionary->setObject(key, string);
    OSSafeReleaseNULL(string);
    return ok;
}

static inline bool dictionarySetBool(OSDictionary *dictionary, const char *key, bool value)
{
    if (!dictionary || !key) return false;
    return dictionary->setObject(key, value ? kOSBooleanTrue : kOSBooleanFalse);
}

static inline OSDictionary *createBatteryData(const BattSnapshot &s)
{
    OSDictionary *data = OSDictionary::withCapacity(12);
    if (!data) return nullptr;
    const uint32_t remaining = capacityMah(s.curCap, s.powerUnit);
    const uint32_t maximum = capacityMah(s.fullCap, s.powerUnit);
    const uint32_t design = capacityMah(s.designCap, s.powerUnit);
    bool ok = dictionarySetString(data, "Serial", s.stableSerial[0] ? s.stableSerial : "X1E-BATTERY") &&
        dictionarySetNumber(data, "RemainingCapacity", remaining) &&
        dictionarySetNumber(data, "MaxCapacity", maximum) &&
        dictionarySetNumber(data, "AppleRawMaxCapacity", maximum) &&
        dictionarySetNumber(data, "DesignCapacity", design) &&
        dictionarySetNumber(data, "Voltage", s.voltageMv) &&
        dictionarySetNumber(data, "AverageCurrent", static_cast<int32_t>(s.amperageMa)) &&
        dictionarySetNumber(data, "CycleCount", s.cycleCount) &&
        dictionarySetNumber(data, "NominalChargeCapacity", maximum) &&
        dictionarySetNumber(data, "PermanentFailureStatus", 0);
    if (!ok) {
        data->release();
        return nullptr;
    }
    return data;
}

} // namespace x1e_batt

class AppleSmartBattery : public IOPMPowerSource {
    OSDeclareDefaultStructors(AppleSmartBattery)
public:
    IOReturn setProperties(OSObject *properties) override;
    void setNum(const char *key, int64_t val) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        OSNumber *n = OSNumber::withNumber((unsigned long long)val, 32);
        if (sym && n) setPSProperty(sym, n);
        OSSafeReleaseNULL(n);
        OSSafeReleaseNULL(sym);
    }
    void setFlag(const char *key, bool val) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        if (sym) setPSProperty(sym, val ? kOSBooleanTrue : kOSBooleanFalse);
        OSSafeReleaseNULL(sym);
    }
    void setString(const char *key, const char *val) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        OSString *str = val ? OSString::withCString(val) : nullptr;
        if (sym && str) setPSProperty(sym, str);
        OSSafeReleaseNULL(str);
        OSSafeReleaseNULL(sym);
    }
    void setDictionary(const char *key, OSDictionary *dictionary) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        if (sym && dictionary) setPSProperty(sym, dictionary);
        OSSafeReleaseNULL(sym);
    }
    void removePSKey(const char *key) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        if (sym) {
            if (properties && properties->getObject(sym)) {
                properties->removeObject(sym);
                settingsChangedSinceUpdate = true;
            }
            if (getProperty(sym)) removeProperty(sym);
            OSSafeReleaseNULL(sym);
        }
    }
    void publishSnapshot(const x1e_batt::BattSnapshot &s) {
        setBatteryInstalled(true);
        setExternalConnected(s.external);
        setExternalChargeCapable(s.external);
        setIsCharging(s.charging);
        setAtWarnLevel(false);
        setAtCriticalLevel(false);
        setCurrentCapacity(s.percent);
        setMaxCapacity(100);
        setVoltage(s.voltageMv > 0 ? (int)s.voltageMv : 8000);
        setAmperage(s.amperageMa);
        if (s.infoValid) setCycleCount((int)s.cycleCount);
        setFlag("FullyCharged", s.full);
        setFlag("AppleRawExternalConnected", s.external);
        setNum("InstantAmperage", s.amperageMa);
        uint32_t rawCurMah = x1e_batt::capacityMah(s.curCap, s.powerUnit);
        uint32_t rawFullMah = x1e_batt::capacityMah(s.fullCap, s.powerUnit);
        uint32_t rawDesMah = x1e_batt::capacityMah(s.designCap, s.powerUnit);
        if (rawFullMah > 0) {
            setNum("AppleRawCurrentCapacity", rawCurMah);
            setNum("AppleRawMaxCapacity", rawFullMah);
            setNum("NominalChargeCapacity", rawFullMah);
        }
        if (rawDesMah > 0) {
            setNum(kIOPMPSDesignCapacityKey, rawDesMah);
        }
        if (s.tempDeciK > 2000u && s.tempDeciK < 4000u) {
            setNum("Temperature", (int64_t)s.tempDeciK * 10);
        }
        const uint32_t tteMinutes = x1e_batt_policy::secondsToMinutes(s.times.tteSec);
        const uint32_t ttfMinutes = x1e_batt_policy::secondsToMinutes(s.times.ttfSec);
        const bool wantFull = s.charging || (s.external && s.full);
        setTimeRemaining(static_cast<int>(wantFull ? ttfMinutes : tteMinutes));
        setNum("AvgTimeToEmpty", tteMinutes);
        setNum("AvgTimeToFull", ttfMinutes);
        setNum("DesignCycleCount9C", 1000);
        setNum("PermanentFailureStatus", 0);
        setNum("FeatureFlags", 1024);
        if (s.stableSerial[0]) setString("Serial", s.stableSerial);
        if (s.model[0]) setString("DeviceName", s.model);
        if (s.manufacturer[0]) setString("Manufacturer", s.manufacturer);
        if (s.manufactureDate) setNum("ManufactureDate", s.manufactureDate);

        OSDictionary *batteryData = x1e_batt::createBatteryData(s);
        if (batteryData) {
            setDictionary("BatteryData", batteryData);
            batteryData->release();
        }
        OSDictionary *chargerData = OSDictionary::withCapacity(4);
        if (chargerData) {
            const uint32_t chargingCurrent = s.charging && s.amperageMa > 0 ? static_cast<uint32_t>(s.amperageMa) : 0u;
            x1e_batt::dictionarySetNumber(chargerData, "ChargingCurrent", chargingCurrent);
            x1e_batt::dictionarySetNumber(chargerData, "ChargingVoltage", s.external ? s.voltageMv : 0u);
            x1e_batt::dictionarySetNumber(chargerData, "NotChargingReason", 0);
            x1e_batt::dictionarySetNumber(chargerData, "ChargerInhibitReason", 0);
            setDictionary("ChargerData", chargerData);
            chargerData->release();
        }
        if (s.external) {
            setAdapterInfo(0);
            setNum("BestAdapterIndex", 0);
            setNum("ChargerCount", 1);
            OSDictionary *adapterDetails = OSDictionary::withCapacity(12);
            if (adapterDetails) {
                const bool wireless = (s.chgSource == 3u);
                x1e_batt::dictionarySetNumber(adapterDetails, "AdapterID", 0x1001);
                x1e_batt::dictionarySetNumber(adapterDetails, "FamilyCode", static_cast<int64_t>(static_cast<int32_t>(0xe000400aU)), 64u);
                x1e_batt::dictionarySetNumber(adapterDetails, "Watts", 65);
                x1e_batt::dictionarySetNumber(adapterDetails, "AdapterVoltage", 20000);
                x1e_batt::dictionarySetNumber(adapterDetails, "Current", 3250);
                x1e_batt::dictionarySetNumber(adapterDetails, "AdapterPowerTier", 2);
                x1e_batt::dictionarySetBool(adapterDetails, "IsWireless", wireless);
                x1e_batt::dictionarySetString(adapterDetails, "Description", wireless ? "wireless charger" : "pd charger");
                x1e_batt::dictionarySetString(adapterDetails, "Name", "65W USB-C Power Adapter");
                x1e_batt::dictionarySetString(adapterDetails, "Manufacturer", "Lenovo");
                setDictionary("AdapterDetails", adapterDetails);
                OSArray *rawAdapters = OSArray::withCapacity(1);
                if (rawAdapters) {
                    rawAdapters->setObject(adapterDetails);
                    const OSSymbol *sym = OSSymbol::withCString("AppleRawAdapterDetails");
                    if (sym) {
                        setPSProperty(sym, rawAdapters);
                        OSSafeReleaseNULL(sym);
                    }
                    rawAdapters->release();
                }
                adapterDetails->release();
            }
        } else {
            setNum("ChargerCount", 0);
            removePSKey("AdapterDetails");
            removePSKey("AppleRawAdapterDetails");
            removePSKey("BestAdapterIndex");
            removePSKey("AdapterInfo");
        }
        OSDictionary *limitData = OSDictionary::withCapacity(6);
        if (limitData) {
            const bool enabled = s.limitAckCount > 0u && s.appliedStop < 100u;
            x1e_batt::dictionarySetBool(limitData, "ShipChargeLimitSupported", true);
            x1e_batt::dictionarySetBool(limitData, "ShipChargeLimitEnabled", enabled);
            x1e_batt::dictionarySetBool(limitData, "ShipChargeLimitCompliant", s.limitHeld);
            x1e_batt::dictionarySetBool(limitData, "ShipChargeLimitComplianceStatePending", s.limitPending);
            x1e_batt::dictionarySetNumber(limitData, "ShipChargeLimitStatus", enabled ? 2 : 1);
            x1e_batt::dictionarySetNumber(limitData, "ShipChargeLimitUiSoc", enabled ? s.appliedStop : 0u);
            setDictionary("ShipChargeLimitData", limitData);
            limitData->release();
        }
        updateStatus();
    }
};

OSDefineMetaClassAndStructors(AppleSmartBattery, IOPMPowerSource)

class AppleSmartBatteryPack : public IOService {
    OSDeclareDefaultStructors(AppleSmartBatteryPack)
public:
    void publishSnapshot(const x1e_batt::BattSnapshot &s) {
        setProperty("ID", 0ULL, 32u);
        setProperty("FeatureFlags", 1024ULL, 32u);
        OSDictionary *batteryData = x1e_batt::createBatteryData(s);
        if (batteryData) {
            setProperty("BatteryData", batteryData);
            batteryData->release();
        }
    }
};

OSDefineMetaClassAndStructors(AppleSmartBatteryPack, IOService)

class AppleSmartBatteryBank : public IOService {
    OSDeclareDefaultStructors(AppleSmartBatteryBank)
public:
    void publishSnapshot(const x1e_batt::BattSnapshot &s) {
        setProperty("ID", 0ULL, 32u);
        OSDictionary *batteryData = x1e_batt::createBatteryData(s);
        if (batteryData) {
            setProperty("BatteryData", batteryData);
            batteryData->release();
        }
    }
};

OSDefineMetaClassAndStructors(AppleSmartBatteryBank, IOService)
