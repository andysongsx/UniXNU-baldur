// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
// Phase 3 native microSD (SDHC2 / qcom,sdhci-msm-v5) IOBlockStorageDevice driver.
//   baldur-sd=1 : strictly read-only, 25 MHz Default Speed, PIO, hotplug
//   baldur-sd=2 : read-write, 50 MHz High-Speed, PIO, hotplug
//   baldur-sd=3 : read-write, 64-bit ADMA2 DMA (apps_smmu SID 0x540 bypass) +
//                 100 MHz SDR104 (1.8V CMD11 + L8B 1.8V + Tassadar DLL + CMD19 tuning),
//                 with automatic fallback to 50 MHz High-Speed + ADMA2 / PIO.
// Starts asynchronously after root UFS so macOS boot is never blocked.
#include "BaldurSdhciProto.h"
#ifndef NATIVE_UFS_SM8850
#define NATIVE_UFS_SM8850 1
#endif
#include "BaldurUfsIdentity.h"
#include "SmmuTakeover.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOBlockStorageDriver.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <string.h>

extern "C" {
int baldur_rpmh_vote_vrm(const char *name, const char *alt_name,
                         uint32_t mv, uint32_t mode, bool enable) __attribute__((weak_import));
int baldur_tlmm_read_cfg(uint32_t pin, uint32_t *cfg_out, uint32_t *inout_out) __attribute__((weak_import));
}

namespace {

using namespace baldurSdhci;

static void cacheClean(const void *start, size_t length) {
  uintptr_t addr = reinterpret_cast<uintptr_t>(start) & ~uintptr_t(63);
  uintptr_t end = reinterpret_cast<uintptr_t>(start) + length;
  for (; addr < end; addr += 64) {
    __asm__ volatile("dc cvac, %0" :: "r"(addr) : "memory");
  }
  __asm__ volatile("dsb sy" ::: "memory");
}

static void cacheCleanInvalidate(const void *start, size_t length) {
  uintptr_t addr = reinterpret_cast<uintptr_t>(start) & ~uintptr_t(63);
  uintptr_t end = reinterpret_cast<uintptr_t>(start) + length;
  for (; addr < end; addr += 64) {
    __asm__ volatile("dc civac, %0" :: "r"(addr) : "memory");
  }
  __asm__ volatile("dsb sy" ::: "memory");
}

struct SdDiag {
  uint32_t mode;
  uint32_t step;
  int32_t err;
  uint32_t cdGpioCfg;
  uint32_t cdGpioIo;
  uint32_t hcVer;
  uint32_t caps0;
  uint32_t vspec;
  uint32_t pwrctl;
  uint32_t ahbCbcr;
  uint32_t appsCbcr;
  uint32_t ocr;
  uint32_t rca;
  uint32_t ccs;
  uint32_t busWidth;
  uint32_t clkHz;
  uint32_t highSpeed;
  uint32_t uhs18v;
  uint32_t sdr104;
  uint32_t uhsFallback;
  uint16_t tuneMask;
  int8_t tunePhase;
  uint32_t dmaOn;
  uint32_t smmuSlot;
  uint32_t smmuBank;
  uint32_t admaErr;
  uint32_t lba0Sig;
  uint32_t lastInt;
  uint32_t hotplugs;
  uint8_t mid;
  char pnm[6];
  uint64_t totalBlocks;
  uint64_t reads;
  uint64_t readBlocks;
  uint64_t readErrors;
  uint64_t writes;
  uint64_t writeBlocks;
  uint64_t writeErrors;
  const char *note;
  const char *smmuNote;
  const char *uhsNote;
};

static SdDiag gDiag = {
  0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
  0, -1, 0, 0xFFFFU, 0xFFFFU, 0, 0, 0, 0,
  0, "-----", 0, 0, 0, 0, 0, 0, 0, "disabled", "none", "none"
};

static int baldur_sd_status_read SYSCTL_HANDLER_ARGS {
  (void)oidp; (void)arg1; (void)arg2;
  char buf[768];
  const unsigned mb = static_cast<unsigned>((gDiag.totalBlocks * 512ULL) >> 20);
  int n = snprintf(buf, sizeof(buf),
      "mode=%u step=%u err=%d note=%s cd=%u(cfg=0x%x) ver=0x%x caps=0x%x vspec=0x%x "
      "ocr=0x%x rca=0x%x ccs=%u width=%u hs=%u uhs=%u sdr104=%u fb=%u(%s) "
      "tune=0x%04x(p=%d) clk=%u dma=%u(smmu=%u/%u:%s,aerr=0x%x) "
      "mid=0x%02x pnm=%s blocks=%llu(%uMiB) lba0=0x%04x "
      "reads=%llu rblks=%llu rerr=%llu writes=%llu wblks=%llu werr=%llu hp=%u int=0x%x",
      gDiag.mode, gDiag.step, gDiag.err, gDiag.note ? gDiag.note : "",
      gDiag.cdGpioIo & 1U, gDiag.cdGpioCfg, gDiag.hcVer, gDiag.caps0, gDiag.vspec,
      gDiag.ocr, gDiag.rca >> 16, gDiag.ccs, gDiag.busWidth, gDiag.highSpeed,
      gDiag.uhs18v, gDiag.sdr104, gDiag.uhsFallback, gDiag.uhsNote ? gDiag.uhsNote : "",
      unsigned(gDiag.tuneMask), int(gDiag.tunePhase), gDiag.clkHz,
      gDiag.dmaOn, gDiag.smmuSlot, gDiag.smmuBank, gDiag.smmuNote ? gDiag.smmuNote : "",
      gDiag.admaErr, unsigned(gDiag.mid), gDiag.pnm,
      static_cast<unsigned long long>(gDiag.totalBlocks), mb, gDiag.lba0Sig,
      static_cast<unsigned long long>(gDiag.reads),
      static_cast<unsigned long long>(gDiag.readBlocks),
      static_cast<unsigned long long>(gDiag.readErrors),
      static_cast<unsigned long long>(gDiag.writes),
      static_cast<unsigned long long>(gDiag.writeBlocks),
      static_cast<unsigned long long>(gDiag.writeErrors),
      gDiag.hotplugs, gDiag.lastInt);
  if (n < 0) return EINVAL;
  if (static_cast<size_t>(n) >= sizeof(buf)) n = static_cast<int>(sizeof(buf) - 1);
  return SYSCTL_OUT(req, buf, static_cast<size_t>(n) + 1);
}

SYSCTL_PROC(_hw, OID_AUTO, baldur_sd_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, baldur_sd_status_read, "A",
            "Baldur SM8850P SDHC2 microSD driver status");

struct MmioMap {
  IOMemoryDescriptor *desc = nullptr;
  IOMemoryMap *map = nullptr;
  volatile uint8_t *base = nullptr;

  bool open(uint64_t pa, uint32_t size) {
    if (base) return true;
    desc = IOMemoryDescriptor::withPhysicalAddress(pa, size, kIODirectionInOut);
    if (!desc) return false;
    map = desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
    if (!map) {
      desc->release();
      desc = nullptr;
      return false;
    }
    base = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    return base != nullptr;
  }

  void close() {
    base = nullptr;
    if (map) { map->release(); map = nullptr; }
    if (desc) { desc->release(); desc = nullptr; }
  }

  uint32_t rd32(uint32_t off) const {
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
  }
  uint16_t rd16(uint32_t off) const {
    uint16_t v = *reinterpret_cast<volatile uint16_t *>(base + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
  }
  uint8_t rd8(uint32_t off) const {
    uint8_t v = *reinterpret_cast<volatile uint8_t *>(base + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
  }
  void wr32(uint32_t off, uint32_t v) const {
    __asm__ volatile("dsb st" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(base + off) = v;
    __asm__ volatile("dsb sy" ::: "memory");
  }
  void wr16(uint32_t off, uint16_t v) const {
    __asm__ volatile("dsb st" ::: "memory");
    *reinterpret_cast<volatile uint16_t *>(base + off) = v;
    __asm__ volatile("dsb sy" ::: "memory");
  }
  void wr8(uint32_t off, uint8_t v) const {
    __asm__ volatile("dsb st" ::: "memory");
    *reinterpret_cast<volatile uint8_t *>(base + off) = v;
    __asm__ volatile("dsb sy" ::: "memory");
  }
};

} // namespace

class BaldurSdhci : public IOBlockStorageDevice {
  OSDeclareDefaultStructors(BaldurSdhci)

  IOLock *gate = nullptr;
  MmioMap sdhc;
  MmioMap gcc;
  uint32_t driverMode = 0;
  bool writable = false;
  uint64_t totalBlocks = 0;
  uint32_t rca = 0;
  bool ccs = false;
  bool uhs18v = false;
  bool smmuReady = false;
  bool dmaReady = false;
  bool online = false;
  bool mediaChanged = false;
  bool ejectedUntilRemoved = false;
  volatile bool stopping = false;
  bool pollerRunning = false;
  uint8_t *pioBuf = nullptr;
  IOBufferMemoryDescriptor *dmaDataBuf = nullptr;
  IOBufferMemoryDescriptor *dmaDescBuf = nullptr;
  uint8_t *dmaDataVa = nullptr;
  uint64_t dmaDataPa = 0;
  Adma2Desc64V3 *dmaDescVa = nullptr;
  uint64_t dmaDescPa = 0;

  static constexpr uint32_t kPioMaxBlocks = 128;        // 64 KiB per PIO CMD18/CMD25
  static constexpr uint32_t kDmaMaxBlocks = 512;        // 256 KiB per ADMA2 CMD18/CMD25 (4 x 64 KiB descs)
  static constexpr uint32_t kDmaBufBytes = kDmaMaxBlocks * 512U;
  static constexpr uint32_t kMaxAdmaDescs = 16;
  static constexpr uint64_t kMaxTransferBytes = 512ULL * 1024ULL;

  void configureCdGpio() {
    MmioMap cdPin;
    if (cdPin.open(kTlmmPa + static_cast<uint64_t>(kCdGpio) * 0x1000ULL, 0x1000U)) {
      uint32_t curCfg = cdPin.rd32(0x00U);
      if (curCfg != 0xFFFFFFFFU) {
        cdPin.wr32(0x00U, curCfg & ~0x0000023FU);
        IODelay(50);
      }
      cdPin.close();
    }
  }

  bool readCdPresent(uint32_t *cfgOut = nullptr, uint32_t *ioOut = nullptr) {
    uint32_t cfg = 0, io = 0;
    if (!baldur_tlmm_read_cfg || baldur_tlmm_read_cfg(kCdGpio, &cfg, &io) != 0) return false;
    gDiag.cdGpioCfg = cfg;
    gDiag.cdGpioIo = io;
    if (cfgOut) *cfgOut = cfg;
    if (ioOut) *ioOut = io;
    return (io & 1U) != 0U;
  }

  bool allocDmaBuffers() {
    if (dmaDataBuf && dmaDescBuf) return true;
    const IOOptionBits opts = static_cast<IOOptionBits>(kIODirectionInOut) |
                              static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
                              static_cast<IOOptionBits>(kIOMemoryMapperNone);
    dmaDataBuf = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, opts, kDmaBufBytes, 4096U);
    dmaDescBuf = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, opts, 4096U, 4096U);
    if (!dmaDataBuf || !dmaDescBuf) {
      freeDmaBuffers();
      gDiag.smmuNote = "dma-alloc-fail";
      return false;
    }
    if (dmaDataBuf->prepare(kIODirectionInOut) != kIOReturnSuccess ||
        dmaDescBuf->prepare(kIODirectionInOut) != kIOReturnSuccess) {
      freeDmaBuffers();
      gDiag.smmuNote = "dma-prep-fail";
      return false;
    }
    IOByteCount dataLen = 0, descLen = 0;
    dmaDataPa = dmaDataBuf->getPhysicalSegment(0, &dataLen);
    dmaDescPa = dmaDescBuf->getPhysicalSegment(0, &descLen);
    dmaDataVa = static_cast<uint8_t *>(dmaDataBuf->getBytesNoCopy());
    dmaDescVa = static_cast<Adma2Desc64V3 *>(dmaDescBuf->getBytesNoCopy());
    if (!dmaDataPa || dataLen < kDmaBufBytes || !dmaDescPa || descLen < 4096U ||
        !dmaDataVa || !dmaDescVa) {
      freeDmaBuffers();
      gDiag.smmuNote = "dma-seg-fail";
      return false;
    }
    memset(dmaDataVa, 0, kDmaBufBytes);
    memset(dmaDescVa, 0, 4096U);
    return true;
  }

  void freeDmaBuffers() {
    dmaDataVa = nullptr;
    dmaDescVa = nullptr;
    dmaDataPa = 0;
    dmaDescPa = 0;
    if (dmaDataBuf) { dmaDataBuf->complete(); dmaDataBuf->release(); dmaDataBuf = nullptr; }
    if (dmaDescBuf) { dmaDescBuf->complete(); dmaDescBuf->release(); dmaDescBuf = nullptr; }
  }

  bool setupSmmuBypass() {
    if (smmuReady) return true;
    if (!allocDmaBuffers()) return false;
    MmioMap smmu;
    if (!smmu.open(kAppsSmmuPa, kUfsSmmuMapBytes)) {
      gDiag.smmuNote = "smmu-map-fail";
      return false;
    }
    auto rd = [&smmu](unsigned off) -> uint32_t { return smmu.rd32(off); };
    auto wr = [&smmu](unsigned off, uint32_t v) { smmu.wr32(off, v); };

    const uint64_t highEnd = (dmaDataPa + kDmaBufBytes > dmaDescPa + 4096ULL)
        ? (dmaDataPa + kDmaBufBytes) : (dmaDescPa + 4096ULL);
    const uint64_t checkBase = (dmaDataPa < dmaDescPa) ? dmaDataPa : dmaDescPa;

    // 1) First check if ABL firmware already provides a validated 48-bit identity bypass for SID 0x540 (zero SMMU writes!)
    BaldurUfsIdentity inh = baldurUfsIdentity(kSdhc2SmmuSid, checkBase, highEnd - checkBase, rd);
    if (!inh.error) {
      smmu.close();
      gDiag.smmuSlot = inh.slot;
      gDiag.smmuBank = inh.bank;
      gDiag.smmuNote = "inherited";
      smmuReady = true;
      return true;
    }

    // 2) Otherwise plan a free top VA64 bypass bank. If ABL left SID 0x540 on a non-VA64 bypass bank
    //    (exact SID match, mask==0, translation disabled SCTLR.M==0), safely redirect only that exact SMR slot.
    UfsSmmuPlan plan = planUfsSmmu(kSdhc2SmmuSid, checkBase, highEnd - checkBase, rd);
    if (plan.error && !strcmp(plan.error, "conflicting UFS stream mapping")) {
      const uint32_t idr0 = rd(0x20), idr1 = rd(0x24);
      const unsigned streams = ((idr0 & 255U) > 128U) ? 128U : (idr0 & 255U);
      const unsigned banks = idr1 & 255U;
      const unsigned pages = 1U << (((idr1 >> 28) & 7U) + 1U);
      unsigned existingSlot = 0xFFFFFFFFU, matches = 0;
      uint32_t existingSmr = 0, existingS2cr = 0;
      for (unsigned i = 0; i < streams; ++i) {
        const uint32_t smr = rd(0x800U + 4U * i);
        if (!(smr & 0x80000000U)) continue;
        const uint32_t mask = (smr >> 16) & 0x7FFFU;
        if (((smr ^ kSdhc2SmmuSid) & 0xFFFFU & ~mask) == 0U) {
          ++matches;
          existingSlot = i;
          existingSmr = smr;
          existingS2cr = rd(0xC00U + 4U * i);
        }
      }
      bool canRedirect = (matches == 1U) && ((existingSmr >> 16) & 0x7FFFU) == 0U &&
                         ((existingSmr & 0xFFFFU) == kSdhc2SmmuSid);
      if (canRedirect && ((existingS2cr >> 16) & 3U) == 0U) {
        const unsigned oldBank = existingS2cr & 255U;
        if (oldBank >= banks || (rd((pages + oldBank) * 4096U) & 1U) != 0U) {
          canRedirect = false; // never redirect an active translating context bank
        }
      }
      if (canRedirect) {
        // Find an unused top bypass bank (no stream maps it, SCTLR.M == 0)
        for (unsigned attempt = 0; attempt < 8U && attempt + 1U < banks; ++attempt) {
          const unsigned candBank = banks - 1U - attempt;
          bool used = false;
          for (unsigned i = 0; i < streams; ++i) {
            const uint32_t smr = rd(0x800U + 4U * i);
            if (!(smr & 0x80000000U)) continue;
            const uint32_t s2cr = rd(0xC00U + 4U * i);
            if (((s2cr >> 16) & 3U) == 0U && (s2cr & 255U) == candBank) { used = true; break; }
          }
          if (used) continue;
          if ((rd((pages + candBank) * 4096U) & 1U) != 0U) continue;
          plan.error = nullptr;
          plan.slot = existingSlot;
          plan.bank = candBank;
          plan.pages = pages;
          plan.reuse = false;
          break;
        }
      }
    }
    if (plan.error) {
      gDiag.smmuSlot = inh.slot;
      gDiag.smmuBank = inh.bank;
      gDiag.smmuNote = plan.error;
      smmu.close();
      return false;
    }
    const char *cfgErr = configureUfsSmmu(plan, kSdhc2SmmuSid, rd, wr);
    if (cfgErr) {
      gDiag.smmuNote = cfgErr;
      smmu.close();
      return false;
    }
    uint32_t tlbStatus = 0;
    unsigned polls = 0;
    bool synced = syncUfsSmmu(rd, wr, [&polls]() -> bool {
      if (++polls > 100000U) return true;
      IODelay(1);
      return false;
    }, tlbStatus);
    smmu.close();
    if (!synced) {
      gDiag.smmuNote = "smmu-tlb-timeout";
      return false;
    }
    gDiag.smmuSlot = plan.slot;
    gDiag.smmuBank = plan.bank;
    gDiag.smmuNote = "ok";
    smmuReady = true;
    return true;
  }

  bool waitCbcrOn(uint32_t off) {
    uint32_t v = gcc.rd32(off);
    if (v == 0xFFFFFFFFU) return false;
    if ((v & kCbcrEnable) == 0U) gcc.wr32(off, v | kCbcrEnable);
    for (unsigned i = 0; i < 500; ++i) {
      v = gcc.rd32(off);
      if (v != 0xFFFFFFFFU && (v & kCbcrClkOff) == 0U) return true;
      IODelay(10);
    }
    return false;
  }

  void disableCbcr(uint32_t off) {
    if (!gcc.base) return;
    uint32_t v = gcc.rd32(off);
    if (v != 0xFFFFFFFFU && (v & kCbcrEnable) != 0U) {
      gcc.wr32(off, v & ~kCbcrEnable);
      IODelay(20);
    }
  }

  bool setSdcc2Clock(uint32_t targetHz) {
    const RcgPlan p = makeSdcc2RcgPlan(targetHz);
    if (targetHz >= 25000000U) {
      uint32_t gpll0 = gcc.rd32(kGccGpll0Vote);
      if (gpll0 != 0xFFFFFFFFU && (gpll0 & 1U) == 0U) {
        gcc.wr32(kGccGpll0Vote, gpll0 | 1U);
        IODelay(50);
      }
    }
    uint32_t cmd = gcc.rd32(kGccSdcc2AppsCmdRcgr);
    if (cmd == 0xFFFFFFFFU) return false;
    if ((cmd & kRcgrRootEn) == 0U) {
      gcc.wr32(kGccSdcc2AppsCmdRcgr, cmd | kRcgrRootEn);
      IODelay(10);
    }
    if (p.m || p.n || p.d) {
      gcc.wr32(kGccSdcc2AppsM, p.m);
      gcc.wr32(kGccSdcc2AppsN, p.n);
      gcc.wr32(kGccSdcc2AppsD, p.d);
    }
    uint32_t curCfg = gcc.rd32(kGccSdcc2AppsCfgRcgr);
    gcc.wr32(kGccSdcc2AppsCfgRcgr, (curCfg & ~0x0000371FU) | p.cfg);
    gcc.wr32(kGccSdcc2AppsCmdRcgr, gcc.rd32(kGccSdcc2AppsCmdRcgr) | kRcgrUpdate);
    for (unsigned i = 0; i < 500; ++i) {
      if ((gcc.rd32(kGccSdcc2AppsCmdRcgr) & kRcgrUpdate) == 0U) {
        gDiag.clkHz = p.hz;
        return true;
      }
      IODelay(10);
    }
    return false;
  }

  void ackPwrctl() {
    for (unsigned tries = 0; tries < 20; ++tries) {
      uint32_t st = sdhc.rd32(kVendorPwrctlStatus) & kPwrctlIntMask;
      gDiag.pwrctl = st;
      if (!st) break;
      sdhc.wr32(kVendorPwrctlClear, st);
      for (unsigned r = 0; r < 10; ++r) {
        if ((sdhc.rd32(kVendorPwrctlStatus) & st) == 0U) break;
        sdhc.wr32(kVendorPwrctlClear, st);
        IODelay(10);
      }
      uint32_t ack = 0;
      if (st & (kPwrctlBusOn | kPwrctlBusOff)) ack |= kPwrctlBusSuccess;
      if (st & (kPwrctlIoHigh | kPwrctlIoLow)) ack |= kPwrctlIoSuccess;
      if (ack) sdhc.wr32(kVendorPwrctlCtl, ack);
      IODelay(50);
    }
  }

  bool resetLines(uint8_t mask) {
    sdhc.wr8(kRegSoftwareReset, mask);
    for (unsigned i = 0; i < 500; ++i) {
      if ((sdhc.rd8(kRegSoftwareReset) & mask) == 0U) return true;
      IODelay(10);
    }
    return false;
  }

  bool enableCardClock(bool on) {
    sdhc.wr16(kRegClockControl, 0);
    if (!on) return true;
    uint32_t vs = sdhc.rd32(kVendorSpec);
    vs &= ~(kVspecMclkSelMask | kVspecClkPwrsave | kVspecHcSelectInEn | kVspecHcSelectInMask);
    vs |= kVspecMclkSelDflt | kVspecIoPadPwrSwitchEn;
    if (uhs18v) vs |= kVspecIoPadPwrSwitch;
    else vs &= ~kVspecIoPadPwrSwitch;
    sdhc.wr32(kVendorSpec, vs);
    gDiag.vspec = sdhc.rd32(kVendorSpec);
    sdhc.wr16(kRegClockControl, kClkIntEn);
    for (unsigned i = 0; i < 500; ++i) {
      if (sdhc.rd16(kRegClockControl) & kClkIntStable) {
        sdhc.wr16(kRegClockControl, kClkIntEn | kClkCardEn);
        IODelay(200);
        return true;
      }
      IODelay(10);
    }
    return false;
  }

  bool sendCmd(uint8_t cmdIdx, uint32_t arg, uint16_t flags, uint32_t respOut[4] = nullptr) {
    const uint32_t waitMask = (flags & kCmdData) || (flags & 0x3U) == kCmdResp48Busy
        ? (kStateCmdInhibit | kStateDatInhibit) : kStateCmdInhibit;
    for (unsigned i = 0; i < 20000; ++i) {
      if ((sdhc.rd32(kRegPresentState) & waitMask) == 0U) break;
      if (i == 19999) { gDiag.lastInt = sdhc.rd32(kRegIntStatus); return false; }
      IODelay(10);
    }
    sdhc.wr32(kRegIntStatus, 0xFFFFFFFFU);
    sdhc.wr32(kRegArgument, arg);
    if (!(flags & kCmdData)) sdhc.wr16(kRegTransferMode, 0);
    sdhc.wr16(kRegCommand, static_cast<uint16_t>((cmdIdx << 8) | flags));

    uint32_t st = 0;
    for (unsigned i = 0; i < 50000; ++i) {
      st = sdhc.rd32(kRegIntStatus);
      if (st & (kIntCmdComplete | kIntError | kIntErrorMask)) break;
      IODelay(5);
    }
    gDiag.lastInt = st;
    if ((st & (kIntError | kIntErrorMask)) || !(st & kIntCmdComplete)) {
      sdhc.wr32(kRegIntStatus, 0xFFFFFFFFU);
      resetLines(kResetCmd | kResetDat);
      return false;
    }
    sdhc.wr32(kRegIntStatus, kIntCmdComplete);
    if (respOut) {
      respOut[0] = sdhc.rd32(kRegResponse0);
      respOut[1] = sdhc.rd32(kRegResponse1);
      respOut[2] = sdhc.rd32(kRegResponse2);
      respOut[3] = sdhc.rd32(kRegResponse3);
    }
    if ((flags & 0x3U) == kCmdResp48Busy) {
      for (unsigned i = 0; i < 50000; ++i) {
        st = sdhc.rd32(kRegIntStatus);
        if (st & (kIntXferComplete | kIntError | kIntErrorMask)) break;
        if ((sdhc.rd32(kRegPresentState) & kStateDatInhibit) == 0U) break;
        if (i < 2000) IODelay(10); else IOSleep(1);
      }
      gDiag.lastInt = st;
      if (st & (kIntError | kIntErrorMask)) {
        sdhc.wr32(kRegIntStatus, 0xFFFFFFFFU);
        resetLines(kResetCmd | kResetDat);
        return false;
      }
      sdhc.wr32(kRegIntStatus, kIntXferComplete);
    }
    return true;
  }

  bool waitCardReady(uint32_t timeoutMs = 500U) {
    uint32_t resp[4] = {};
    for (unsigned i = 0; i < 40; ++i) {
      if (!sendCmd(13U, rca, kCmdIdxChk | kCmdCrcChk | kCmdResp48, resp)) return false;
      if (resp[0] & kR1ErrorMask) return false;
      if (isCardReadyForData(resp[0])) return true;
      IODelay(50);
    }
    for (uint32_t ms = 0; ms < timeoutMs; ++ms) {
      IOSleep(1);
      if (!sendCmd(13U, rca, kCmdIdxChk | kCmdCrcChk | kCmdResp48, resp)) return false;
      if (resp[0] & kR1ErrorMask) return false;
      if (isCardReadyForData(resp[0])) return true;
    }
    return false;
  }

  bool readStatus64Pio(uint8_t cmdIdx, uint32_t arg, uint8_t out[64]) {
    for (unsigned i = 0; i < 10000; ++i) {
      if ((sdhc.rd32(kRegPresentState) & (kStateCmdInhibit | kStateDatInhibit)) == 0U) break;
      if (i == 9999) return false;
      IODelay(10);
    }
    sdhc.wr32(kRegIntStatus, 0xFFFFFFFFU);
    sdhc.wr8(kRegTimeoutControl, 0x0EU);
    sdhc.wr16(kRegBlockSize, 64U);
    sdhc.wr16(kRegBlockCount, 1U);
    sdhc.wr32(kRegArgument, arg);
    sdhc.wr16(kRegTransferMode, kTmodeRead);
    sdhc.wr16(kRegCommand, static_cast<uint16_t>((cmdIdx << 8) | kCmdData | kCmdIdxChk | kCmdCrcChk | kCmdResp48));

    uint32_t st = 0;
    for (unsigned i = 0; i < 30000; ++i) {
      st = sdhc.rd32(kRegIntStatus);
      if (st & (kIntCmdComplete | kIntError | kIntErrorMask)) break;
      IODelay(5);
    }
    gDiag.lastInt = st;
    if ((st & (kIntError | kIntErrorMask)) || !(st & kIntCmdComplete)) {
      sdhc.wr32(kRegIntStatus, 0xFFFFFFFFU);
      resetLines(kResetCmd | kResetDat);
      return false;
    }
    sdhc.wr32(kRegIntStatus, kIntCmdComplete);

    for (unsigned i = 0; i < 30000; ++i) {
      st = sdhc.rd32(kRegIntStatus);
      if (st & (kIntBufReadReady | kIntError | kIntErrorMask)) break;
      IODelay(5);
    }
    gDiag.lastInt = st;
    if ((st & (kIntError | kIntErrorMask)) || !(st & kIntBufReadReady)) {
      sdhc.wr32(kRegIntStatus, 0xFFFFFFFFU);
      resetLines(kResetCmd | kResetDat);
      return false;
    }
    sdhc.wr32(kRegIntStatus, kIntBufReadReady);
    uint32_t *w = reinterpret_cast<uint32_t *>(out);
    for (unsigned k = 0; k < 16; ++k) {
      w[k] = *reinterpret_cast<volatile uint32_t *>(sdhc.base + kRegBufferData);
    }
    __asm__ volatile("dsb ld" ::: "memory");

    for (unsigned i = 0; i < 30000; ++i) {
      st = sdhc.rd32(kRegIntStatus);
      if (st & (kIntXferComplete | kIntError | kIntErrorMask)) break;
      IODelay(5);
    }
    gDiag.lastInt = st;
    sdhc.wr32(kRegIntStatus, kIntXferComplete);
    if (st & (kIntError | kIntErrorMask)) {
      sdhc.wr32(kRegIntStatus, 0xFFFFFFFFU);
      resetLines(kResetCmd | kResetDat);
      return false;
    }
    return true;
  }

  bool xferBlocksAdma2(uint64_t lba, uint32_t count, bool isWrite) {
    if (!count || count > kDmaMaxBlocks || !dmaDataVa || !dmaDescVa) return false;
    const uint32_t bytes = count * 512U;
    const uint32_t nDesc = buildAdma2Table64V3(dmaDescVa, kMaxAdmaDescs, dmaDataPa, bytes);
    if (!nDesc) return false;

    cacheClean(dmaDescVa, static_cast<size_t>(nDesc) * sizeof(Adma2Desc64V3));
    if (isWrite) {
      cacheClean(dmaDataVa, bytes);
    } else {
      cacheCleanInvalidate(dmaDataVa, bytes);
    }

    for (unsigned i = 0; i < 25000; ++i) {
      if ((sdhc.rd32(kRegPresentState) & (kStateCmdInhibit | kStateDatInhibit)) == 0U) break;
      if (i == 24999) return false;
      if (i < 2000) IODelay(10); else IOSleep(1);
    }

    uint8_t hc1 = sdhc.rd8(kRegHostControl1);
    hc1 = static_cast<uint8_t>((hc1 & ~kHostDmaSelMask) | kHostDmaAdma2_64);
    sdhc.wr8(kRegHostControl1, hc1);
    sdhc.wr32(kRegAdmaSysAddrLo, static_cast<uint32_t>(dmaDescPa & 0xFFFFFFFFULL));
    sdhc.wr32(kRegAdmaSysAddrHi, static_cast<uint32_t>(dmaDescPa >> 32));
    sdhc.wr32(kRegIntStatus, 0xFFFFFFFFU);
    sdhc.wr8(kRegTimeoutControl, 0x0EU);
    sdhc.wr16(kRegBlockSize, 512U);
    sdhc.wr16(kRegBlockCount, static_cast<uint16_t>(count));
    const uint32_t arg = ccs ? static_cast<uint32_t>(lba) : static_cast<uint32_t>(lba * 512ULL);
    sdhc.wr32(kRegArgument, arg);
    uint16_t tmode = kTmodeDmaEn | (isWrite ? 0U : kTmodeRead);
    if (count > 1U) tmode |= (kTmodeMultiBlk | kTmodeBlkCntEn);
    sdhc.wr16(kRegTransferMode, tmode);
    const uint8_t cmdIdx = isWrite ? ((count > 1U) ? 25U : 24U) : ((count > 1U) ? 18U : 17U);
    sdhc.wr16(kRegCommand, static_cast<uint16_t>((cmdIdx << 8) | kCmdData | kCmdIdxChk | kCmdCrcChk | kCmdResp48));

    uint32_t st = 0;
    for (unsigned i = 0; i < 50000; ++i) {
      st = sdhc.rd32(kRegIntStatus);
      if (st & (kIntCmdComplete | kIntError | kIntErrorMask)) break;
      IODelay(2);
    }
    gDiag.lastInt = st;
    if ((st & (kIntError | kIntErrorMask)) || !(st & kIntCmdComplete)) {
      gDiag.admaErr = sdhc.rd8(kRegAdmaErrorStatus);
      sdhc.wr32(kRegIntStatus, 0xFFFFFFFFU);
      resetLines(kResetCmd | kResetDat);
      return false;
    }
    sdhc.wr32(kRegIntStatus, kIntCmdComplete);

    for (unsigned i = 0; i < 60000; ++i) {
      st = sdhc.rd32(kRegIntStatus);
      if (st & (kIntXferComplete | kIntError | kIntErrorMask)) break;
      if (st & kIntDmaInt) sdhc.wr32(kRegIntStatus, kIntDmaInt);
      if (i < 500) IODelay(10);
      else if (i < 2000) IODelay(50);
      else IOSleep(1);
    }
    gDiag.lastInt = st;
    if ((st & (kIntError | kIntErrorMask)) || !(st & kIntXferComplete)) {
      gDiag.admaErr = sdhc.rd8(kRegAdmaErrorStatus);
      sdhc.wr32(kRegIntStatus, 0xFFFFFFFFU);
      resetLines(kResetCmd | kResetDat);
      if (count > 1U) sendCmd(12U, 0, kCmdIdxChk | kCmdCrcChk | kCmdResp48Busy);
      return false;
    }
    sdhc.wr32(kRegIntStatus, kIntXferComplete);
    if (count > 1U) {
      if (!sendCmd(12U, 0, kCmdIdxChk | kCmdCrcChk | kCmdResp48Busy)) return false;
    }
    if (isWrite) {
      return waitCardReady(500U);
    }
    cacheCleanInvalidate(dmaDataVa, bytes);
    return true;
  }

  bool readBlocksPio(uint64_t lba, uint32_t count, uint8_t *dst) {
    if (!count || count > kPioMaxBlocks) return false;
    for (unsigned i = 0; i < 20000; ++i) {
      if ((sdhc.rd32(kRegPresentState) & (kStateCmdInhibit | kStateDatInhibit)) == 0U) break;
      if (i == 19999) return false;
      IODelay(10);
    }
    sdhc.wr32(kRegIntStatus, 0xFFFFFFFFU);
    sdhc.wr8(kRegTimeoutControl, 0x0EU);
    sdhc.wr16(kRegBlockSize, 512U);
    sdhc.wr16(kRegBlockCount, static_cast<uint16_t>(count));
    const uint32_t arg = ccs ? static_cast<uint32_t>(lba) : static_cast<uint32_t>(lba * 512ULL);
    sdhc.wr32(kRegArgument, arg);
    const uint16_t tmode = (count > 1U)
        ? static_cast<uint16_t>(kTmodeMultiBlk | kTmodeRead | kTmodeBlkCntEn)
        : kTmodeRead;
    sdhc.wr16(kRegTransferMode, tmode);
    const uint8_t cmdIdx = (count > 1U) ? 18U : 17U;
    sdhc.wr16(kRegCommand, static_cast<uint16_t>((cmdIdx << 8) | kCmdData | kCmdIdxChk | kCmdCrcChk | kCmdResp48));

    uint32_t st = 0;
    for (unsigned i = 0; i < 50000; ++i) {
      st = sdhc.rd32(kRegIntStatus);
      if (st & (kIntCmdComplete | kIntError | kIntErrorMask)) break;
      IODelay(5);
    }
    gDiag.lastInt = st;
    if ((st & (kIntError | kIntErrorMask)) || !(st & kIntCmdComplete)) {
      sdhc.wr32(kRegIntStatus, 0xFFFFFFFFU);
      resetLines(kResetCmd | kResetDat);
      return false;
    }
    sdhc.wr32(kRegIntStatus, kIntCmdComplete);

    for (uint32_t b = 0; b < count; ++b) {
      for (unsigned i = 0; i < 100000; ++i) {
        st = sdhc.rd32(kRegIntStatus);
        if (st & (kIntBufReadReady | kIntError | kIntErrorMask)) break;
        IODelay(2);
      }
      gDiag.lastInt = st;
      if ((st & (kIntError | kIntErrorMask)) || !(st & kIntBufReadReady)) {
        sdhc.wr32(kRegIntStatus, 0xFFFFFFFFU);
        resetLines(kResetCmd | kResetDat);
        if (count > 1U) sendCmd(12U, 0, kCmdIdxChk | kCmdCrcChk | kCmdResp48Busy);
        return false;
      }
      sdhc.wr32(kRegIntStatus, kIntBufReadReady);
      uint32_t *w = reinterpret_cast<uint32_t *>(dst + static_cast<size_t>(b) * 512U);
      for (unsigned k = 0; k < 128; ++k) {
        w[k] = *reinterpret_cast<volatile uint32_t *>(sdhc.base + kRegBufferData);
      }
      __asm__ volatile("dsb ld" ::: "memory");
    }

    for (unsigned i = 0; i < 50000; ++i) {
      st = sdhc.rd32(kRegIntStatus);
      if (st & (kIntXferComplete | kIntError | kIntErrorMask)) break;
      IODelay(5);
    }
    gDiag.lastInt = st;
    sdhc.wr32(kRegIntStatus, kIntXferComplete);
    if (st & (kIntError | kIntErrorMask)) {
      sdhc.wr32(kRegIntStatus, 0xFFFFFFFFU);
      resetLines(kResetCmd | kResetDat);
      if (count > 1U) sendCmd(12U, 0, kCmdIdxChk | kCmdCrcChk | kCmdResp48Busy);
      return false;
    }
    if (count > 1U) {
      if (!sendCmd(12U, 0, kCmdIdxChk | kCmdCrcChk | kCmdResp48Busy)) return false;
    }
    return true;
  }

  bool writeBlocksPio(uint64_t lba, uint32_t count, const uint8_t *src) {
    if (!count || count > kPioMaxBlocks) return false;
    for (unsigned i = 0; i < 25000; ++i) {
      if ((sdhc.rd32(kRegPresentState) & (kStateCmdInhibit | kStateDatInhibit)) == 0U) break;
      if (i == 24999) return false;
      if (i < 2000) IODelay(10); else IOSleep(1);
    }
    sdhc.wr32(kRegIntStatus, 0xFFFFFFFFU);
    sdhc.wr8(kRegTimeoutControl, 0x0EU);
    sdhc.wr16(kRegBlockSize, 512U);
    sdhc.wr16(kRegBlockCount, static_cast<uint16_t>(count));
    const uint32_t arg = ccs ? static_cast<uint32_t>(lba) : static_cast<uint32_t>(lba * 512ULL);
    sdhc.wr32(kRegArgument, arg);
    const uint16_t tmode = (count > 1U)
        ? static_cast<uint16_t>(kTmodeMultiBlk | kTmodeBlkCntEn)
        : 0U;
    sdhc.wr16(kRegTransferMode, tmode);
    const uint8_t cmdIdx = (count > 1U) ? 25U : 24U;
    sdhc.wr16(kRegCommand, static_cast<uint16_t>((cmdIdx << 8) | kCmdData | kCmdIdxChk | kCmdCrcChk | kCmdResp48));

    uint32_t st = 0;
    for (unsigned i = 0; i < 50000; ++i) {
      st = sdhc.rd32(kRegIntStatus);
      if (st & (kIntCmdComplete | kIntError | kIntErrorMask)) break;
      IODelay(5);
    }
    gDiag.lastInt = st;
    if ((st & (kIntError | kIntErrorMask)) || !(st & kIntCmdComplete)) {
      sdhc.wr32(kRegIntStatus, 0xFFFFFFFFU);
      resetLines(kResetCmd | kResetDat);
      return false;
    }
    sdhc.wr32(kRegIntStatus, kIntCmdComplete);

    for (uint32_t b = 0; b < count; ++b) {
      for (unsigned i = 0; i < 50000; ++i) {
        st = sdhc.rd32(kRegIntStatus);
        if (st & (kIntBufWriteReady | kIntError | kIntErrorMask)) break;
        if (i < 5000) IODelay(2); else IOSleep(1);
      }
      gDiag.lastInt = st;
      if ((st & (kIntError | kIntErrorMask)) || !(st & kIntBufWriteReady)) {
        sdhc.wr32(kRegIntStatus, 0xFFFFFFFFU);
        resetLines(kResetCmd | kResetDat);
        if (count > 1U) sendCmd(12U, 0, kCmdIdxChk | kCmdCrcChk | kCmdResp48Busy);
        return false;
      }
      sdhc.wr32(kRegIntStatus, kIntBufWriteReady);
      const uint32_t *w = reinterpret_cast<const uint32_t *>(src + static_cast<size_t>(b) * 512U);
      for (unsigned k = 0; k < 128; ++k) {
        *reinterpret_cast<volatile uint32_t *>(sdhc.base + kRegBufferData) = w[k];
      }
      __asm__ volatile("dsb st" ::: "memory");
    }

    for (unsigned i = 0; i < 50000; ++i) {
      st = sdhc.rd32(kRegIntStatus);
      if (st & (kIntXferComplete | kIntError | kIntErrorMask)) break;
      if (i < 5000) IODelay(5); else IOSleep(1);
    }
    gDiag.lastInt = st;
    sdhc.wr32(kRegIntStatus, kIntXferComplete);
    if (st & (kIntError | kIntErrorMask)) {
      sdhc.wr32(kRegIntStatus, 0xFFFFFFFFU);
      resetLines(kResetCmd | kResetDat);
      if (count > 1U) sendCmd(12U, 0, kCmdIdxChk | kCmdCrcChk | kCmdResp48Busy);
      return false;
    }
    if (count > 1U) {
      if (!sendCmd(12U, 0, kCmdIdxChk | kCmdCrcChk | kCmdResp48Busy)) return false;
    }
    return waitCardReady(500U);
  }

  void powerDownQuiet() {
    if (sdhc.base) {
      enableCardClock(false);
      sdhc.wr8(kRegPowerControl, kPwrOff);
      IODelay(100);
      ackPwrctl();
      sdhc.close();
    }
    if (gcc.base) {
      disableCbcr(kGccSdcc2AppsCbcr);
      disableCbcr(kGccSdcc2AhbCbcr);
    }
    if (baldur_rpmh_vote_vrm) {
      baldur_rpmh_vote_vrm("L8B_E0", "ldob8", 0U, 0U, false);
      baldur_rpmh_vote_vrm("L9B_E0", "ldob9", 0U, 0U, false);
    }
    totalBlocks = 0;
    rca = 0;
    ccs = false;
    uhs18v = false;
    dmaReady = false;
    gDiag.highSpeed = 0;
    gDiag.uhs18v = 0;
    gDiag.sdr104 = 0;
    gDiag.dmaOn = 0;
    gDiag.clkHz = 0;
    gDiag.busWidth = 0;
    gDiag.totalBlocks = 0;
  }

  // Qualcomm SDCC5.1 Tassadar DLL init (sdhci-msm.c msm_init_cm_dll)
  bool initTassadarDll(uint32_t clkHz) {
    uint32_t vs = sdhc.rd32(kVendorSpec);
    sdhc.wr32(kVendorSpec, vs & ~kVspecClkPwrsave);
    sdhc.wr32(kVendorDllConfig, kKaanapaliDllConfig);

    uint32_t c = sdhc.rd32(kVendorDllConfig);
    sdhc.wr32(kVendorDllConfig, c & ~kDllCkOutEn);
    uint32_t c2 = sdhc.rd32(kVendorDllConfig2);
    sdhc.wr32(kVendorDllConfig2, c2 | kDllCfg2ClkDisable);

    c = sdhc.rd32(kVendorDllConfig);
    sdhc.wr32(kVendorDllConfig, c | kDllRst);
    c = sdhc.rd32(kVendorDllConfig);
    sdhc.wr32(kVendorDllConfig, c | kDllPdn);

    // Program MCLK_FREQ in DLL_CONFIG_2 based on XO=19.2 MHz
    c2 = sdhc.rd32(kVendorDllConfig2);
    const uint64_t mult = (c2 & kDllCfg2FllCycleCnt) ? 8ULL : 4ULL;
    const uint32_t mclkFreq = static_cast<uint32_t>((static_cast<uint64_t>(clkHz) * mult + 9600000ULL) / 19200000ULL);
    c2 = (c2 & ~(0xFFU << 10)) | ((mclkFreq & 0xFFU) << 10);
    sdhc.wr32(kVendorDllConfig2, c2);
    IODelay(10);

    c = sdhc.rd32(kVendorDllConfig);
    sdhc.wr32(kVendorDllConfig, c & ~kDllRst);
    c = sdhc.rd32(kVendorDllConfig);
    sdhc.wr32(kVendorDllConfig, c & ~kDllPdn);
    c2 = sdhc.rd32(kVendorDllConfig2);
    sdhc.wr32(kVendorDllConfig2, c2 & ~kDllCfg2ClkDisable);

    // Tassadar DLL USR_CTL + DLL_CONFIG_3 (low-freq value 0x08 for <150 MHz)
    sdhc.wr32(kVendorDllUsrCtl, kDllUsrCtlTassadar);
    uint32_t c3 = sdhc.rd32(kVendorDllConfig3);
    sdhc.wr32(kVendorDllConfig3, (c3 & ~0xFFU) | kDllCfg3LowFreq);

    c = sdhc.rd32(kVendorDllConfig);
    sdhc.wr32(kVendorDllConfig, c | kDllEn);
    c = sdhc.rd32(kVendorDllConfig);
    sdhc.wr32(kVendorDllConfig, c | kDllCkOutEn);

    for (unsigned i = 0; i < 200; ++i) {
      if (sdhc.rd32(kVendorDllStatus) & kDllLock) return true;
      IODelay(5);
    }
    return false;
  }

  bool setDllPhase(uint8_t phase) {
    if (phase > 15U) return false;
    uint32_t c = sdhc.rd32(kVendorDllConfig);
    c = (c & ~(kDllCdrEn | kDllCkOutEn)) | kDllCdrExtEn | kDllEn;
    sdhc.wr32(kVendorDllConfig, c);
    for (unsigned i = 0; i < 100; ++i) {
      if ((sdhc.rd32(kVendorDllConfig) & kDllCkOutEn) == 0U) break;
      IODelay(2);
    }
    c = sdhc.rd32(kVendorDllConfig);
    c = (c & ~kDllCdrSelExtMask) | (static_cast<uint32_t>(kDllGrayPhase[phase]) << kDllCdrSelExtShift);
    sdhc.wr32(kVendorDllConfig, c);
    sdhc.wr32(kVendorDllConfig, c | kDllCkOutEn);
    for (unsigned i = 0; i < 100; ++i) {
      if ((sdhc.rd32(kVendorDllConfig) & kDllCkOutEn) != 0U) break;
      IODelay(2);
    }
    c = sdhc.rd32(kVendorDllConfig);
    sdhc.wr32(kVendorDllConfig, (c | kDllCdrEn) & ~kDllCdrExtEn);
    return true;
  }

  bool switchSignalVoltage18v() {
    if (!sendCmd(11U, 0U, kCmdIdxChk | kCmdCrcChk | kCmdResp48)) {
      gDiag.uhsNote = "cmd11-fail";
      return false;
    }
    enableCardClock(false);
    // Card drives DAT[3:0] low to acknowledge voltage switch
    bool datLow = false;
    for (unsigned i = 0; i < 500; ++i) {
      if ((sdhc.rd32(kRegPresentState) & kStateDatLinesMask) == 0U) { datLow = true; break; }
      IODelay(10);
    }
    if (!datLow) {
      gDiag.uhsNote = "cmd11-dat-not-low";
      return false;
    }
    sdhc.wr16(kRegHostControl2, sdhc.rd16(kRegHostControl2) | kHc2Vdd180);
    if (baldur_rpmh_vote_vrm("L8B_E0", "ldob8", 1800U, 7U, true) != 0) {
      gDiag.uhsNote = "l8b-1p8-fail";
      return false;
    }
    uhs18v = true;
    uint32_t vs = sdhc.rd32(kVendorSpec);
    sdhc.wr32(kVendorSpec, vs | kVspecIoPadPwrSwitchEn | kVspecIoPadPwrSwitch);
    IOSleep(10);
    ackPwrctl();
    if (!enableCardClock(true)) {
      gDiag.uhsNote = "1p8-clk-fail";
      return false;
    }
    IOSleep(2);
    bool datHigh = false;
    for (unsigned i = 0; i < 500; ++i) {
      if ((sdhc.rd32(kRegPresentState) & kStateDatLinesMask) == kStateDatLinesMask) { datHigh = true; break; }
      IODelay(10);
    }
    if (!datHigh) {
      gDiag.uhsNote = "cmd11-dat-not-high";
      return false;
    }
    gDiag.uhs18v = 1U;
    return true;
  }

  bool tryUpgradeSdr104_100MHz(const uint8_t goldenLba0[512]) {
    uint8_t st64[64] = {};
    if (!readStatus64Pio(6U, kCmd6CheckSdr104Arg, st64) || !parseCmd6Sdr104Supported(st64)) {
      gDiag.uhsNote = "cmd6-sdr104-unsup";
      return false;
    }
    memset(st64, 0, sizeof(st64));
    if (!readStatus64Pio(6U, kCmd6SwitchSdr104Arg, st64) || !parseCmd6Sdr104Switched(st64)) {
      gDiag.uhsNote = "cmd6-sdr104-fail";
      return false;
    }
    IOSleep(2);

    uint16_t hc2 = sdhc.rd16(kRegHostControl2);
    hc2 = static_cast<uint16_t>((hc2 & ~kHc2UhsMask) | kHc2UhsSdr104 | kHc2Vdd180);
    sdhc.wr16(kRegHostControl2, hc2);

    enableCardClock(false);
    if (!setSdcc2Clock(100000000U) || !enableCardClock(true)) {
      gDiag.uhsNote = "clk-100m-fail";
      return false;
    }
    IOSleep(2);

    if (!initTassadarDll(100000000U)) {
      gDiag.uhsNote = "dll-lock-fail";
      return false;
    }

    uint16_t validMask = 0;
    for (uint8_t phase = 0; phase < 16U; ++phase) {
      setDllPhase(phase);
      uint8_t blk[64] = {};
      if (readStatus64Pio(19U, 0U, blk) && memcmp(blk, kTuningBlock64, 64U) == 0) {
        validMask |= static_cast<uint16_t>(1U << phase);
      }
    }
    gDiag.tuneMask = validMask;
    const int best = selectBestDllPhase(validMask);
    gDiag.tunePhase = static_cast<int8_t>(best);
    if (best < 0) {
      gDiag.uhsNote = "tune-no-phase";
      return false;
    }
    setDllPhase(static_cast<uint8_t>(best));

    // Verify 4 consecutive sectors starting at LBA 0 at 100 MHz
    uint8_t checkBuf[2048] = {};
    if (!readBlocksPio(0ULL, 4U, checkBuf) || memcmp(checkBuf, goldenLba0, 512U) != 0) {
      gDiag.uhsNote = "100m-lba0-mismatch";
      return false;
    }
    gDiag.sdr104 = 1U;
    gDiag.highSpeed = 1U;
    gDiag.uhsNote = "sdr104-100m-ok";
    return true;
  }

  bool tryUpgradeHighSpeed50MHz(const uint8_t goldenLba0[512]) {
    uint8_t st64[64] = {};
    if (!readStatus64Pio(6U, kCmd6CheckHsArg, st64)) return false;
    if (!parseCmd6HighSpeedSupported(st64)) return false;
    memset(st64, 0, sizeof(st64));
    if (!readStatus64Pio(6U, kCmd6SwitchHsArg, st64)) return false;
    if (!parseCmd6HighSpeedSwitched(st64)) return false;
    IOSleep(2);

    const uint8_t prevHc1 = sdhc.rd8(kRegHostControl1);
    sdhc.wr8(kRegHostControl1, prevHc1 | kHostHighSpeed);
    enableCardClock(false);
    bool ok = setSdcc2Clock(50000000U) && enableCardClock(true);
    if (ok) {
      IOSleep(2);
      uint8_t checkLba0[512] = {};
      ok = readBlocksPio(0ULL, 1U, checkLba0) && (memcmp(checkLba0, goldenLba0, 512U) == 0);
    }
    if (ok) {
      gDiag.highSpeed = 1U;
      return true;
    }

    sdhc.wr8(kRegHostControl1, prevHc1 & static_cast<uint8_t>(~kHostHighSpeed));
    enableCardClock(false);
    setSdcc2Clock(25000000U);
    enableCardClock(true);
    IOSleep(2);
    gDiag.highSpeed = 0U;
    return false;
  }

  bool tryEnableAdma2(const uint8_t goldenLba0[512]) {
    dmaReady = false;
    gDiag.dmaOn = 0;
    if ((gDiag.caps0 & (1U << 19)) == 0U || (gDiag.caps0 & (1U << 28)) == 0U) {
      gDiag.smmuNote = "no-adma2-64-cap";
      return false;
    }
    if (!setupSmmuBypass()) return false;
    memset(dmaDataVa, 0x5A, 512U);
    if (!xferBlocksAdma2(0ULL, 1U, false)) {
      gDiag.smmuNote = "adma2-lba0-err";
      return false;
    }
    if (memcmp(dmaDataVa, goldenLba0, 512U) != 0) {
      gDiag.smmuNote = "adma2-lba0-cmp";
      return false;
    }
    dmaReady = true;
    gDiag.dmaOn = 1U;
    return true;
  }

  bool bringUpOnce(uint32_t mode, bool allowUhs18v) {
    gDiag.mode = mode;
    gDiag.step = 1;
    gDiag.err = 0;
    gDiag.highSpeed = 0;
    gDiag.uhs18v = 0;
    gDiag.sdr104 = 0;
    gDiag.dmaOn = 0;
    gDiag.tuneMask = 0;
    gDiag.tunePhase = -1;
    gDiag.note = "cd-check";
    uhs18v = false;
    dmaReady = false;

    if (!baldur_tlmm_read_cfg || !baldur_rpmh_vote_vrm) {
      gDiag.err = -ENOTSUP;
      gDiag.note = "no-powermgr";
      return false;
    }
    configureCdGpio();
    readCdPresent();

    // Step 2: Vote isolated microSD power rails L9B (vmmc 2.96V) & L8B (vqmmc 2.96V)
    gDiag.step = 2;
    gDiag.note = "vrm-rails";
    if (baldur_rpmh_vote_vrm("L9B_E0", "ldob9", 2960U, 7U, true) != 0) {
      gDiag.err = -EIO;
      gDiag.note = "vmmc-l9b-fail";
      return false;
    }
    if (baldur_rpmh_vote_vrm("L8B_E0", "ldob8", 2960U, 7U, true) != 0) {
      gDiag.err = -EIO;
      gDiag.note = "vqmmc-l8b-fail";
      powerDownQuiet();
      return false;
    }
    IOSleep(100);
    readCdPresent();

    // Step 3: Configure SDC2 pads (6 mA clk/cmd/data, pull-up cmd/data, no-pull clk)
    gDiag.step = 3;
    gDiag.note = "tlmm-pads";
    {
      MmioMap pad;
      if (!pad.open(kTlmmPa + kTlmmSdc2Off, 0x1000U)) {
        gDiag.err = -ENOMEM;
        gDiag.note = "tlmm-map-fail";
        powerDownQuiet();
        return false;
      }
      uint32_t cur = pad.rd32(0);
      if (cur != 0xFFFFFFFFU) pad.wr32(0, formatSdc2PadReg(cur, 6U));
      pad.close();
    }

    // Step 4: Map GCC, pulse SDCC2 BCR, start 400 kHz apps clock + AHB clock
    gDiag.step = 4;
    gDiag.note = "gcc-clocks";
    if (!gcc.open(kGccPa, kGccSdcc2MapSize)) {
      gDiag.err = -ENOMEM;
      gDiag.note = "gcc-map-fail";
      powerDownQuiet();
      return false;
    }
    gcc.wr32(kGccSdcc2Bcr, 1U);
    IODelay(20);
    gcc.wr32(kGccSdcc2Bcr, 0U);
    IODelay(20);
    if (!setSdcc2Clock(400000U)) {
      gDiag.err = -ETIMEDOUT;
      gDiag.note = "rcg-400k-fail";
      powerDownQuiet();
      return false;
    }
    if (!waitCbcrOn(kGccSdcc2AhbCbcr)) {
      gDiag.ahbCbcr = gcc.rd32(kGccSdcc2AhbCbcr);
      gDiag.err = -ETIMEDOUT;
      gDiag.note = "ahb-cbcr-fail";
      powerDownQuiet();
      return false;
    }
    if (!waitCbcrOn(kGccSdcc2AppsCbcr)) {
      gDiag.appsCbcr = gcc.rd32(kGccSdcc2AppsCbcr);
      gDiag.err = -ETIMEDOUT;
      gDiag.note = "apps-cbcr-fail";
      powerDownQuiet();
      return false;
    }
    gDiag.ahbCbcr = gcc.rd32(kGccSdcc2AhbCbcr);
    gDiag.appsCbcr = gcc.rd32(kGccSdcc2AppsCbcr);

    // Step 5: Map SDHC2 MMIO and initialize Qualcomm SDHCI v5 controller
    gDiag.step = 5;
    gDiag.note = "sdhc-init";
    if (!sdhc.open(kSdhc2Pa, kSdhc2Size)) {
      gDiag.err = -ENOMEM;
      gDiag.note = "sdhc-map-fail";
      powerDownQuiet();
      return false;
    }
    gDiag.hcVer = sdhc.rd16(kRegHostVersion);
    gDiag.caps0 = sdhc.rd32(kRegCapabilities0);
    if (gDiag.hcVer == 0xFFFFU || gDiag.caps0 == 0xFFFFFFFFU) {
      gDiag.err = -EIO;
      gDiag.note = "sdhc-mmio-dead";
      powerDownQuiet();
      return false;
    }

    sdhc.wr32(kVendorSpec, (0x00000A9CU & ~kVspecClkPwrsave) | kVspecIoPadPwrSwitchEn);
    sdhc.wr32(kVendorSpecCaps0, gDiag.caps0 | (1U << 24) | (1U << 25) | (1U << 26));
    sdhc.wr32(kVendorPwrctlMask, 0);
    ackPwrctl();
    if (!resetLines(kResetAll)) {
      gDiag.err = -ETIMEDOUT;
      gDiag.note = "sw-reset-fail";
      powerDownQuiet();
      return false;
    }
    ackPwrctl();

    uint32_t vs = sdhc.rd32(kVendorSpec);
    vs = (vs & ~(kVspecMclkSelMask | kVspecClkPwrsave | kVspecIoPadPwrSwitch)) |
         kVspecMclkSelDflt | kVspecIoPadPwrSwitchEn;
    sdhc.wr32(kVendorSpec, vs);
    sdhc.wr8(kRegHostControl1, 0);
    sdhc.wr16(kRegHostControl2, 0);
    sdhc.wr8(kRegPowerControl, kPwrOff);
    IODelay(100);
    ackPwrctl();
    sdhc.wr8(kRegPowerControl, kPwr33On);
    IODelay(200);
    ackPwrctl();

    if (!enableCardClock(true)) {
      gDiag.err = -ETIMEDOUT;
      gDiag.note = "clk-en-fail";
      powerDownQuiet();
      return false;
    }
    sdhc.wr32(kRegIntStatusEn, 0xFFFF01FFU);
    sdhc.wr32(kRegIntSignalEn, 0);
    sdhc.wr32(kRegIntStatus, 0xFFFFFFFFU);
    IOSleep(20);

    // Step 6: Standard SD enumeration (+ optional S18R / CMD11 for UHS-I 1.8V)
    gDiag.step = 6;
    gDiag.note = "cmd0";
    if (!sendCmd(0U, 0U, kCmdRespNone)) { gDiag.err = -EIO; powerDownQuiet(); return false; }
    IOSleep(5);

    gDiag.note = "cmd8";
    uint32_t resp[4] = {};
    bool sd2 = sendCmd(8U, 0x000001AAU, kCmdIdxChk | kCmdCrcChk | kCmdResp48, resp) &&
               ((resp[0] & 0xFFFU) == 0x1AAU);

    gDiag.note = "acmd41";
    const uint32_t acmd41Arg = (sd2 ? (1U << 30) : 0U) |
                               ((sd2 && allowUhs18v) ? (1U << 24) : 0U) |
                               0x00FF8000U;
    bool ready = false;
    for (unsigned attempt = 0; attempt < 200; ++attempt) {
      if (!sendCmd(55U, 0U, kCmdIdxChk | kCmdCrcChk | kCmdResp48, resp)) {
        IOSleep(5);
        continue;
      }
      if (!sendCmd(41U, acmd41Arg, kCmdResp48, resp)) {
        IOSleep(5);
        continue;
      }
      gDiag.ocr = resp[0];
      if (resp[0] & (1U << 31)) {
        ccs = (resp[0] & (1U << 30)) != 0U;
        gDiag.ccs = ccs ? 1U : 0U;
        ready = true;
        break;
      }
      IOSleep(5);
    }
    if (!ready) { gDiag.err = -ETIMEDOUT; powerDownQuiet(); return false; }

    if (allowUhs18v && (gDiag.ocr & (1U << 24))) {
      gDiag.note = "cmd11-1p8v";
      if (!switchSignalVoltage18v()) {
        powerDownQuiet();
        return false;
      }
    }

    gDiag.note = "cmd2-cid";
    if (!sendCmd(2U, 0U, kCmdCrcChk | kCmdResp136, resp)) { gDiag.err = -EIO; powerDownQuiet(); return false; }
    parseCidInfo(resp, &gDiag.mid, gDiag.pnm);

    gDiag.note = "cmd3-rca";
    if (!sendCmd(3U, 0U, kCmdIdxChk | kCmdCrcChk | kCmdResp48, resp)) { gDiag.err = -EIO; powerDownQuiet(); return false; }
    rca = resp[0] & 0xFFFF0000U;
    gDiag.rca = rca;

    gDiag.note = "cmd9-csd";
    if (!sendCmd(9U, rca, kCmdCrcChk | kCmdResp136, resp)) { gDiag.err = -EIO; powerDownQuiet(); return false; }
    totalBlocks = parseCsdCapacityBlocks(resp);
    gDiag.totalBlocks = totalBlocks;
    if (totalBlocks < 16ULL) { gDiag.err = -EINVAL; powerDownQuiet(); return false; }

    gDiag.note = "cmd7-select";
    if (!sendCmd(7U, rca, kCmdIdxChk | kCmdCrcChk | kCmdResp48Busy, resp)) { gDiag.err = -EIO; powerDownQuiet(); return false; }

    gDiag.note = "acmd6-4bit";
    if (sendCmd(55U, rca, kCmdIdxChk | kCmdCrcChk | kCmdResp48, resp) &&
        sendCmd(6U, 2U, kCmdIdxChk | kCmdCrcChk | kCmdResp48, resp)) {
      sdhc.wr8(kRegHostControl1, sdhc.rd8(kRegHostControl1) | kHost4Bit);
      gDiag.busWidth = 4U;
    } else {
      gDiag.busWidth = 1U;
    }

    // Step 7: Raise SD clock to 25 MHz Default Speed first
    gDiag.step = 7;
    gDiag.note = "clk-25m";
    enableCardClock(false);
    if (!setSdcc2Clock(25000000U) || !enableCardClock(true)) {
      gDiag.err = -ETIMEDOUT;
      powerDownQuiet();
      return false;
    }
    if (!ccs) {
      sendCmd(16U, 512U, kCmdIdxChk | kCmdCrcChk | kCmdResp48, resp);
    }

    // Step 8: Golden LBA 0 read at 25 MHz PIO
    gDiag.step = 8;
    gDiag.note = "lba0-read";
    if (!readBlocksPio(0ULL, 1U, pioBuf)) {
      gDiag.err = -EIO;
      powerDownQuiet();
      return false;
    }
    gDiag.lba0Sig = static_cast<uint32_t>(pioBuf[510]) | (static_cast<uint32_t>(pioBuf[511]) << 8);
    uint8_t goldenLba0[512];
    memcpy(goldenLba0, pioBuf, sizeof(goldenLba0));

    // Speed upgrade: 100 MHz SDR104 if 1.8V UHS-I succeeded, else 50 MHz High-Speed
    if (uhs18v && gDiag.busWidth == 4U) {
      if (!tryUpgradeSdr104_100MHz(goldenLba0)) {
        // Cleanly power-cycle and let caller retry at 3.0V 50 MHz High-Speed
        powerDownQuiet();
        return false;
      }
    } else if (mode >= 2U) {
      tryUpgradeHighSpeed50MHz(goldenLba0);
    }

    // Optional 64-bit ADMA2 DMA bring-up & golden LBA 0 self-test (mode >= 3)
    if (mode >= 3U) {
      tryEnableAdma2(goldenLba0);
    }

    gDiag.step = 9;
    gDiag.err = 0;
    if (!writable) gDiag.note = "ready-ro";
    else if (dmaReady && gDiag.sdr104) gDiag.note = "ready-dma-sdr104";
    else if (dmaReady && gDiag.highSpeed) gDiag.note = "ready-dma-hs50";
    else if (dmaReady) gDiag.note = "ready-dma-25m";
    else if (gDiag.sdr104) gDiag.note = "ready-pio-sdr104";
    else if (gDiag.highSpeed) gDiag.note = "ready-pio-hs50";
    else gDiag.note = "ready-pio-25m";
    return true;
  }

  bool bringUpHardware(uint32_t mode) {
    gDiag.uhsFallback = 0;
    gDiag.uhsNote = "none";
    if (mode >= 3U) {
      if (bringUpOnce(mode, true)) return true;
      // UHS-I 1.8V / 100 MHz failed -> cleanly power cycle & fall back to 3.0V 50 MHz + ADMA2
      gDiag.uhsFallback = 1U;
      IOSleep(30);
    }
    return bringUpOnce(mode, false);
  }

  static void hotplugPollerEntry(void *arg, wait_result_t) {
    BaldurSdhci *self = static_cast<BaldurSdhci *>(arg);
    if (self) self->hotplugLoop();
    thread_terminate(current_thread());
  }

  void hotplugLoop() {
    uint32_t stableHigh = 0;
    uint32_t stableLow = 0;
    uint32_t failCooldown = 0;
    while (!stopping) {
      IOSleep(250);
      if (stopping) break;
      const bool present = readCdPresent();
      if (present) {
        stableHigh++;
        stableLow = 0;
      } else {
        stableLow++;
        stableHigh = 0;
        ejectedUntilRemoved = false;
        failCooldown = 0;
      }

      if (online && stableLow >= 2U) {
        IOLockLock(gate);
        const bool wasOnline = online;
        if (wasOnline) {
          online = false;
          mediaChanged = true;
          powerDownQuiet();
          gDiag.step = 1;
          gDiag.err = -ENODEV;
          gDiag.note = "card-removed";
          gDiag.hotplugs++;
        }
        IOLockUnlock(gate);
        if (wasOnline) {
          IOLog("BALDUR-SD: card removed (hotplug #%u)\n", gDiag.hotplugs);
          messageClients(kIOMessageMediaStateHasChanged,
                         reinterpret_cast<void *>(static_cast<uintptr_t>(kIOMediaStateOffline)));
        }
      } else if (!online && !ejectedUntilRemoved && stableHigh >= 2U) {
        if (failCooldown > 0U) {
          failCooldown--;
          continue;
        }
        IOLockLock(gate);
        bool broughtUp = false;
        if (!online && !stopping) {
          broughtUp = bringUpHardware(driverMode);
          if (broughtUp) {
            online = true;
            mediaChanged = true;
            gDiag.hotplugs++;
          }
        }
        IOLockUnlock(gate);
        if (broughtUp) {
          IOLog("BALDUR-SD: card inserted (hotplug #%u) pnm=%s blocks=%llu clk=%uHz dma=%u %s\n",
                gDiag.hotplugs, gDiag.pnm, static_cast<unsigned long long>(totalBlocks),
                gDiag.clkHz, gDiag.dmaOn, writable ? "RW" : "RO");
          messageClients(kIOMessageMediaStateHasChanged,
                         reinterpret_cast<void *>(static_cast<uintptr_t>(kIOMediaStateOnline)));
        } else {
          failCooldown = 8U;
        }
      }
    }
    pollerRunning = false;
    release();
  }

public:
  bool start(IOService *provider) override {
    if (!IOBlockStorageDevice::start(provider)) return false;
    uint32_t mode = 0;
    if (!PE_parse_boot_argn("baldur-sd", &mode, sizeof(mode)) || mode == 0U) return false;
    driverMode = mode;
    writable = (mode >= 2U);
    gate = IOLockAlloc();
    pioBuf = static_cast<uint8_t *>(IOMallocZeroData(static_cast<size_t>(kPioMaxBlocks) * 512U));
    if (!gate || !pioBuf) {
      gDiag.err = -ENOMEM;
      gDiag.note = "alloc-fail";
      return false;
    }

    configureCdGpio();
    const bool cardPresentAtBoot = readCdPresent();
    if (cardPresentAtBoot) {
      if (bringUpHardware(mode)) {
        online = true;
        mediaChanged = true;
      } else {
        IOLog("BALDUR-SD: boot card init stopped at step=%u (%s) err=%d cd=%u\n",
              gDiag.step, gDiag.note ? gDiag.note : "", gDiag.err, gDiag.cdGpioIo & 1U);
      }
    } else {
      gDiag.mode = mode;
      gDiag.step = 1;
      gDiag.err = -ENODEV;
      gDiag.note = "slot-empty";
    }

    OSDictionary *chars = OSDictionary::withCapacity(1);
    OSString *med = OSString::withCString(kIOPropertyMediumTypeSolidStateKey);
    if (chars && med && chars->setObject(kIOPropertyMediumTypeKey, med)) {
      setProperty(kIOPropertyDeviceCharacteristicsKey, chars);
    }
    OSSafeReleaseNULL(med);
    OSSafeReleaseNULL(chars);

    static const struct { const char *key; uint64_t val; } kReadLimits[] = {
      { kIOMaximumBlockCountReadKey, kMaxTransferBytes / 512ULL },
      { kIOMaximumByteCountReadKey, kMaxTransferBytes },
      { kIOMaximumSegmentCountReadKey, kMaxTransferBytes / 4096ULL },
    };
    for (const auto &lim : kReadLimits) {
      if (OSNumber *n = OSNumber::withNumber(lim.val, 64)) {
        setProperty(lim.key, n);
        n->release();
      }
    }
    if (writable) {
      static const struct { const char *key; uint64_t val; } kWriteLimits[] = {
        { kIOMaximumBlockCountWriteKey, kMaxTransferBytes / 512ULL },
        { kIOMaximumByteCountWriteKey, kMaxTransferBytes },
        { kIOMaximumSegmentCountWriteKey, kMaxTransferBytes / 4096ULL },
      };
      for (const auto &lim : kWriteLimits) {
        if (OSNumber *n = OSNumber::withNumber(lim.val, 64)) {
          setProperty(lim.key, n);
          n->release();
        }
      }
    }

    IOLog("BALDUR-SD: started mode=%u (%s) online=%u note=%s pnm=%s blocks=%llu clk=%uHz dma=%u\n",
          driverMode, writable ? "RW" : "RO", online ? 1U : 0U,
          gDiag.note ? gDiag.note : "", gDiag.pnm,
          static_cast<unsigned long long>(totalBlocks), gDiag.clkHz, gDiag.dmaOn);
    registerService();

    retain();
    pollerRunning = true;
    thread_t th = nullptr;
    if (kernel_thread_start(hotplugPollerEntry, this, &th) == KERN_SUCCESS && th) {
      thread_deallocate(th);
    } else {
      pollerRunning = false;
      release();
    }
    return true;
  }

  void stop(IOService *provider) override {
    stopping = true;
    if (gate) {
      IOLockLock(gate);
      online = false;
      powerDownQuiet();
      IOLockUnlock(gate);
    }
    IOBlockStorageDevice::stop(provider);
  }

  void free() override {
    sdhc.close();
    gcc.close();
    freeDmaBuffers();
    if (pioBuf) { IOFreeData(pioBuf, static_cast<size_t>(kPioMaxBlocks) * 512U); pioBuf = nullptr; }
    if (gate) { IOLockFree(gate); gate = nullptr; }
    IOBlockStorageDevice::free();
  }

  IOReturn doEjectMedia() override {
    if (!gate) return kIOReturnNotReady;
    IOLockLock(gate);
    const bool wasOnline = online;
    online = false;
    ejectedUntilRemoved = true;
    mediaChanged = true;
    powerDownQuiet();
    gDiag.step = 1;
    gDiag.err = 0;
    gDiag.note = "ejected";
    IOLockUnlock(gate);
    if (wasOnline) {
      messageClients(kIOMessageMediaStateHasChanged,
                     reinterpret_cast<void *>(static_cast<uintptr_t>(kIOMediaStateOffline)));
    }
    return kIOReturnSuccess;
  }

  IOReturn doFormatMedia(UInt64) override { return writable ? kIOReturnSuccess : kIOReturnLockedWrite; }
  UInt32 doGetFormatCapacities(UInt64 *capacities, UInt32 capacitiesMaxCount) const override {
    if (capacities && capacitiesMaxCount >= 1U && totalBlocks > 0ULL) {
      capacities[0] = totalBlocks * 512ULL;
      return 1U;
    }
    return 0U;
  }
  char *getVendorString() override { return const_cast<char *>("Baldur"); }
  char *getProductString() override {
    return const_cast<char *>(writable ? "microSD Card Reader" : "microSD Card Reader (RO)");
  }
  char *getRevisionString() override { return const_cast<char *>("3.0"); }
  char *getAdditionalDeviceInfoString() override {
    return const_cast<char *>(dmaReady ? "SM8850P SDHC2 ADMA2" : "SM8850P SDHC2 PIO");
  }
  IOReturn reportBlockSize(UInt64 *value) override { *value = 512; return kIOReturnSuccess; }
  IOReturn reportEjectability(bool *value) override { *value = true; return kIOReturnSuccess; }
  IOReturn reportMaxValidBlock(UInt64 *value) override { *value = totalBlocks ? (totalBlocks - 1) : 0; return kIOReturnSuccess; }
  IOReturn reportMediaState(bool *present, bool *changed) override {
    if (gate) IOLockLock(gate);
    *present = online;
    if (changed) {
      *changed = mediaChanged;
      mediaChanged = false;
    }
    if (gate) IOLockUnlock(gate);
    return kIOReturnSuccess;
  }
  IOReturn reportPollRequirements(bool *pollRequired, bool *pollIsExpensive) override {
    *pollRequired = false;
    *pollIsExpensive = false;
    return kIOReturnSuccess;
  }
  IOReturn reportRemovability(bool *value) override { *value = true; return kIOReturnSuccess; }
  IOReturn reportWriteProtection(bool *value) override { *value = !writable; return kIOReturnSuccess; }
  IOReturn doSynchronizeCache() override {
    if (!gate) return kIOReturnNotReady;
    IOLockLock(gate);
    IOReturn ret = kIOReturnSuccess;
    if (online && sdhc.base) {
      ret = waitCardReady(500U) ? kIOReturnSuccess : kIOReturnIOError;
    }
    IOLockUnlock(gate);
    return ret;
  }
  IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) override { return doSynchronizeCache(); }
  IOReturn getWriteCacheState(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }

  IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
                            IOStorageAttributes *, IOStorageCompletion *completion) override {
    if (!buffer || !completion || !completion->action) return kIOReturnBadArgument;
    const IODirection dir = buffer->getDirection();
    const bool isWrite = (dir == kIODirectionOut);
    if (dir != kIODirectionIn && !isWrite) {
      completion->action(completion->target, completion->parameter, kIOReturnBadArgument, 0);
      return kIOReturnSuccess;
    }
    if (isWrite && !writable) {
      completion->action(completion->target, completion->parameter, kIOReturnLockedWrite, 0);
      return kIOReturnSuccess;
    }
    IOLockLock(gate);
    if (!online || !sdhc.base) {
      IOLockUnlock(gate);
      completion->action(completion->target, completion->parameter, kIOReturnNotReady, 0);
      return kIOReturnSuccess;
    }
    if (block >= totalBlocks || nblks > totalBlocks - block) {
      IOLockUnlock(gate);
      completion->action(completion->target, completion->parameter, kIOReturnBadArgument, 0);
      return kIOReturnSuccess;
    }
    uint64_t doneBytes = 0;
    uint64_t curLba = block;
    uint64_t rem = nblks;
    IOReturn status = kIOReturnSuccess;
    while (rem > 0) {
      const bool useDma = dmaReady && dmaDataVa != nullptr;
      const uint32_t maxBlk = useDma ? kDmaMaxBlocks : kPioMaxBlocks;
      const uint32_t chunk = (rem > maxBlk) ? maxBlk : static_cast<uint32_t>(rem);
      const uint64_t chunkBytes = static_cast<uint64_t>(chunk) * 512ULL;
      uint8_t *ioPtr = useDma ? dmaDataVa : pioBuf;

      if (isWrite) {
        const uint64_t copied = buffer->readBytes(doneBytes, ioPtr, chunkBytes);
        if (copied != chunkBytes) {
          gDiag.writeErrors++;
          status = kIOReturnIOError;
          break;
        }
        bool ok = useDma ? xferBlocksAdma2(curLba, chunk, true)
                         : writeBlocksPio(curLba, chunk, ioPtr);
        if (!ok && waitCardReady(200U)) {
          ok = useDma ? xferBlocksAdma2(curLba, chunk, true)
                      : writeBlocksPio(curLba, chunk, ioPtr);
        }
        if (!ok) {
          gDiag.writeErrors++;
          status = kIOReturnIOError;
          break;
        }
        gDiag.writeBlocks += chunk;
      } else {
        bool ok = useDma ? xferBlocksAdma2(curLba, chunk, false)
                         : readBlocksPio(curLba, chunk, ioPtr);
        if (!ok) {
          ok = useDma ? xferBlocksAdma2(curLba, chunk, false)
                      : readBlocksPio(curLba, chunk, ioPtr);
        }
        if (!ok) {
          gDiag.readErrors++;
          status = kIOReturnIOError;
          break;
        }
        const uint64_t copied = buffer->writeBytes(doneBytes, ioPtr, chunkBytes);
        if (copied != chunkBytes) {
          gDiag.readErrors++;
          status = kIOReturnIOError;
          break;
        }
        gDiag.readBlocks += chunk;
      }
      doneBytes += chunkBytes;
      curLba += chunk;
      rem -= chunk;
    }
    if (isWrite) gDiag.writes++; else gDiag.reads++;
    IOLockUnlock(gate);
    completion->action(completion->target, completion->parameter, status, doneBytes);
    return kIOReturnSuccess;
  }
};

OSDefineMetaClassAndStructors(BaldurSdhci, IOBlockStorageDevice)

static void baldurSdhciWorker(void *arg, wait_result_t) {
  IOService *provider = static_cast<IOService *>(arg);
  IOSleep(1500);
  BaldurSdhci *dev = OSTypeAlloc(BaldurSdhci);
  if (dev) {
    if (dev->init(nullptr) && dev->attach(provider)) {
      if (!dev->start(provider)) {
        dev->detach(provider);
      }
    }
    dev->release();
  }
  if (provider) provider->release();
  thread_terminate(current_thread());
}

extern "C" void baldur_sdhci_spawn_async(IOService *provider) {
  if (!provider) return;
  uint32_t mode = 0;
  if (!PE_parse_boot_argn("baldur-sd", &mode, sizeof(mode)) || mode == 0U) return;
  provider->retain();
  thread_t th = nullptr;
  if (kernel_thread_start(baldurSdhciWorker, provider, &th) == KERN_SUCCESS && th) {
    thread_deallocate(th);
  } else {
    provider->release();
  }
}
