// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
// Clean-room SDHC2 (qcom,sdhci-msm-v5) hardware constants and pure protocol helpers.
// All register offsets verified against mainline Linux kaanapali.dtsi, gcc-kaanapali.c,
// pinctrl-kaanapali.c, and sdhci-msm.c.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace baldurSdhci {

// Physical MMIO bases on SM8850P (Kaanapali)
constexpr uint64_t kSdhc2Pa = 0x08804000ULL;
constexpr uint32_t kSdhc2Size = 0x1000U;
constexpr uint64_t kGccPa = 0x00100000ULL;
constexpr uint32_t kGccSdcc2MapSize = 0x60000U; // covers 0x14000..0x52024
constexpr uint64_t kTlmmPa = 0x0f100000ULL;
constexpr uint32_t kTlmmSdc2Off = 0xdd000U;
constexpr uint64_t kAppsSmmuPa = 0x15000000ULL;
constexpr uint16_t kSdhc2SmmuSid = 0x540U;      // kaanapali.dtsi: iommus = <&apps_smmu 0x540 0x0>
constexpr uint32_t kCdGpio = 55U;               // active high, bias-disable

// GCC SDCC2 clock & reset registers (gcc-kaanapali.c)
constexpr uint32_t kGccSdcc2Bcr = 0x14000U;
constexpr uint32_t kGccSdcc2AppsCbcr = 0x14004U;
constexpr uint32_t kGccSdcc2AhbCbcr = 0x14014U;
constexpr uint32_t kGccSdcc2AppsCmdRcgr = 0x1401cU;
constexpr uint32_t kGccSdcc2AppsCfgRcgr = 0x14020U;
constexpr uint32_t kGccSdcc2AppsM = 0x14024U;
constexpr uint32_t kGccSdcc2AppsN = 0x14028U;
constexpr uint32_t kGccSdcc2AppsD = 0x1402cU;
constexpr uint32_t kGccGpll0Vote = 0x52020U;

constexpr uint32_t kCbcrEnable = 1U << 0;
constexpr uint32_t kCbcrClkOff = 1U << 31;
constexpr uint32_t kRcgrUpdate = 1U << 0;
constexpr uint32_t kRcgrRootEn = 1U << 1;

// Standard SDHCI registers (offset from kSdhc2Pa)
constexpr uint32_t kRegBlockSize = 0x04U;
constexpr uint32_t kRegBlockCount = 0x06U;
constexpr uint32_t kRegArgument = 0x08U;
constexpr uint32_t kRegTransferMode = 0x0CU;
constexpr uint32_t kRegCommand = 0x0EU;
constexpr uint32_t kRegResponse0 = 0x10U;
constexpr uint32_t kRegResponse1 = 0x14U;
constexpr uint32_t kRegResponse2 = 0x18U;
constexpr uint32_t kRegResponse3 = 0x1CU;
constexpr uint32_t kRegBufferData = 0x20U;
constexpr uint32_t kRegPresentState = 0x24U;
constexpr uint32_t kRegHostControl1 = 0x28U;
constexpr uint32_t kRegPowerControl = 0x29U;
constexpr uint32_t kRegClockControl = 0x2CU;
constexpr uint32_t kRegTimeoutControl = 0x2EU;
constexpr uint32_t kRegSoftwareReset = 0x2FU;
constexpr uint32_t kRegIntStatus = 0x30U;
constexpr uint32_t kRegIntStatusEn = 0x34U;
constexpr uint32_t kRegIntSignalEn = 0x38U;
constexpr uint32_t kRegHostControl2 = 0x3EU;
constexpr uint32_t kRegCapabilities0 = 0x40U;
constexpr uint32_t kRegCapabilities1 = 0x44U;
constexpr uint32_t kRegAdmaErrorStatus = 0x54U;
constexpr uint32_t kRegAdmaSysAddrLo = 0x58U;
constexpr uint32_t kRegAdmaSysAddrHi = 0x5CU;
constexpr uint32_t kRegHostVersion = 0xFEU;

// Present State bits
constexpr uint32_t kStateCmdInhibit = 1U << 0;
constexpr uint32_t kStateDatInhibit = 1U << 1;
constexpr uint32_t kStateDatLinesShift = 20U;
constexpr uint32_t kStateDatLinesMask = 0xFU << kStateDatLinesShift;

// Int Status bits
constexpr uint32_t kIntCmdComplete = 1U << 0;
constexpr uint32_t kIntXferComplete = 1U << 1;
constexpr uint32_t kIntDmaInt = 1U << 3;
constexpr uint32_t kIntBufWriteReady = 1U << 4;
constexpr uint32_t kIntBufReadReady = 1U << 5;
constexpr uint32_t kIntError = 1U << 15;
constexpr uint32_t kIntErrorMask = 0xFFFF0000U;

// Software Reset bits
constexpr uint8_t kResetAll = 0x01U;
constexpr uint8_t kResetCmd = 0x02U;
constexpr uint8_t kResetDat = 0x04U;

// Power Control (0x29): 3.3V (0x7 << 1 = 0x0E) + SD Bus Power (0x01)
constexpr uint8_t kPwr33On = 0x0FU;
constexpr uint8_t kPwrOff = 0x00U;

// Clock Control (0x2C)
constexpr uint16_t kClkIntEn = 1U << 0;
constexpr uint16_t kClkIntStable = 1U << 1;
constexpr uint16_t kClkCardEn = 1U << 2;

// Host Control 1 (0x28)
constexpr uint8_t kHost4Bit = 1U << 1;
constexpr uint8_t kHostHighSpeed = 1U << 2;
constexpr uint8_t kHostDmaSelMask = 3U << 3;
constexpr uint8_t kHostDmaAdma2_32 = 2U << 3;
constexpr uint8_t kHostDmaAdma2_64 = 3U << 3;

// Host Control 2 (0x3E)
constexpr uint16_t kHc2UhsMask = 0x0007U;
constexpr uint16_t kHc2UhsSdr12 = 0x0000U;
constexpr uint16_t kHc2UhsSdr25 = 0x0001U;
constexpr uint16_t kHc2UhsSdr50 = 0x0002U;
constexpr uint16_t kHc2UhsSdr104 = 0x0003U;
constexpr uint16_t kHc2Vdd180 = 1U << 3;

// Transfer Mode (0x0C)
constexpr uint16_t kTmodeDmaEn = 1U << 0;
constexpr uint16_t kTmodeBlkCntEn = 1U << 1;
constexpr uint16_t kTmodeRead = 1U << 4;
constexpr uint16_t kTmodeMultiBlk = 1U << 5;

// Command (0x0E) flags
constexpr uint16_t kCmdRespNone = 0x00U;
constexpr uint16_t kCmdResp136 = 0x01U;
constexpr uint16_t kCmdResp48 = 0x02U;
constexpr uint16_t kCmdResp48Busy = 0x03U;
constexpr uint16_t kCmdCrcChk = 0x08U;
constexpr uint16_t kCmdIdxChk = 0x10U;
constexpr uint16_t kCmdData = 0x20U;

// Qualcomm SDHCI v5 vendor offsets (sdhci-msm.c sdhci_msm_v5_offset)
constexpr uint32_t kVendorDllConfig = 0x200U;
constexpr uint32_t kVendorDllStatus = 0x208U;
constexpr uint32_t kVendorSpec = 0x20CU;
constexpr uint32_t kVendorSpecCaps0 = 0x21CU;
constexpr uint32_t kVendorPwrctlStatus = 0x240U;
constexpr uint32_t kVendorPwrctlMask = 0x244U;
constexpr uint32_t kVendorPwrctlClear = 0x248U;
constexpr uint32_t kVendorPwrctlCtl = 0x24CU;
constexpr uint32_t kVendorSpec3 = 0x250U;
constexpr uint32_t kVendorDllConfig2 = 0x254U;
constexpr uint32_t kVendorDllConfig3 = 0x258U;
constexpr uint32_t kVendorDdrConfig = 0x25CU;
constexpr uint32_t kVendorDllUsrCtl = 0x388U;

// CORE_DLL_CONFIG / STATUS / CONFIG_2 / CONFIG_3 / USR_CTL bits (sdhci-msm.c)
constexpr uint32_t kDllLock = 1U << 7;
constexpr uint32_t kDllEn = 1U << 16;
constexpr uint32_t kDllCdrEn = 1U << 17;
constexpr uint32_t kDllCkOutEn = 1U << 18;
constexpr uint32_t kDllCdrExtEn = 1U << 19;
constexpr uint32_t kDllCdrSelExtShift = 20U;
constexpr uint32_t kDllCdrSelExtMask = 0xFU << kDllCdrSelExtShift;
constexpr uint32_t kDllPdn = 1U << 29;
constexpr uint32_t kDllRst = 1U << 30;
constexpr uint32_t kDllCfg2FllCycleCnt = 1U << 18;
constexpr uint32_t kDllCfg2ClkDisable = 1U << 21;
constexpr uint32_t kDllCfg3LowFreq = 0x08U;
constexpr uint32_t kDllUsrCtlTassadar = 0x10800U | (1U << 26) | (1U << 27) | (1U << 29);
constexpr uint32_t kKaanapaliDllConfig = 0x0007442CU; // kaanapali.dtsi: qcom,dll-config

// CORE_VENDOR_SPEC bits
constexpr uint32_t kVspecClkPwrsave = 1U << 1;
constexpr uint32_t kVspecMclkSelMask = 3U << 8;
constexpr uint32_t kVspecMclkSelDflt = 2U << 8;
constexpr uint32_t kVspecIoPadPwrSwitchEn = 1U << 15;
constexpr uint32_t kVspecIoPadPwrSwitch = 1U << 16;
constexpr uint32_t kVspecHcSelectInEn = 1U << 18;
constexpr uint32_t kVspecHcSelectInMask = 7U << 19;

// CORE_PWRCTL status/ack bits
constexpr uint32_t kPwrctlBusOff = 1U << 0;
constexpr uint32_t kPwrctlBusOn = 1U << 1;
constexpr uint32_t kPwrctlIoLow = 1U << 2;
constexpr uint32_t kPwrctlIoHigh = 1U << 3;
constexpr uint32_t kPwrctlIntMask = 0xFU;
constexpr uint32_t kPwrctlBusSuccess = 1U << 0;
constexpr uint32_t kPwrctlIoSuccess = 1U << 2;

// SDHCI 3.00 64-bit ADMA2 descriptor (12 bytes packed; HostControl1 DMA_SEL=0b11, V4_MODE=0)
constexpr uint16_t kAdma2Valid = 1U << 0;
constexpr uint16_t kAdma2End = 1U << 1;
constexpr uint16_t kAdma2Tran = 2U << 4;

struct __attribute__((packed)) Adma2Desc64V3 {
  uint16_t attr;
  uint16_t length; // 1..65535 bytes; 0 encodes 65536 bytes (64 KiB)
  uint32_t addrLo;
  uint32_t addrHi;
};
static_assert(sizeof(Adma2Desc64V3) == 12, "SDHCI 3.0 64-bit ADMA2 descriptor must be 12 bytes");

// Build a 64-bit ADMA2 descriptor chain for a contiguous physical buffer.
// Returns number of descriptors written (0 on error).
static inline uint32_t buildAdma2Table64V3(Adma2Desc64V3 *table, uint32_t maxDescs,
                                           uint64_t physAddr, uint32_t totalBytes) {
  if (!table || !maxDescs || !totalBytes || (totalBytes & 3U) != 0U) return 0U;
  uint32_t count = 0U;
  uint64_t curPa = physAddr;
  uint32_t rem = totalBytes;
  while (rem > 0U) {
    if (count >= maxDescs) return 0U;
    const uint32_t seg = (rem > 65536U) ? 65536U : rem;
    rem -= seg;
    table[count].attr = static_cast<uint16_t>(kAdma2Valid | kAdma2Tran | (rem == 0U ? kAdma2End : 0U));
    table[count].length = (seg == 65536U) ? 0U : static_cast<uint16_t>(seg);
    table[count].addrLo = static_cast<uint32_t>(curPa & 0xFFFFFFFFULL);
    table[count].addrHi = static_cast<uint32_t>(curPa >> 32);
    curPa += seg;
    count++;
  }
  return count;
}

struct RcgPlan {
  uint32_t cfg;
  uint32_t m;
  uint32_t n;
  uint32_t d;
  uint32_t hz;
};

// Matches ftbl_gcc_sdcc2_apps_clk_src + gcc_parent_map_8 in gcc-kaanapali.c:
//   P_BI_TCXO = 0 (19.2 MHz), P_GCC_GPLL0_OUT_EVEN = 6 (300 MHz).
static inline RcgPlan makeSdcc2RcgPlan(uint32_t targetHz) {
  if (targetHz >= 100000000U) {
    // 300 MHz / 3 = 100 MHz: src=6, hid_div=2*3-1=5, bypass mode=0
    return { (6U << 8) | 5U, 0U, 0U, 0U, 100000000U };
  }
  if (targetHz >= 50000000U) {
    // 300 MHz / 6 = 50 MHz: src=6, hid_div=2*6-1=11, bypass mode=0
    return { (6U << 8) | 11U, 0U, 0U, 0U, 50000000U };
  }
  if (targetHz >= 25000000U) {
    // 300 MHz / 12 = 25 MHz: src=6, hid_div=2*12-1=23, bypass mode=0
    return { (6U << 8) | 23U, 0U, 0U, 0U, 25000000U };
  }
  // 19.2 MHz / 12 * (1 / 4) = 400 kHz: src=0, hid_div=23, dual-edge mode=2, M=1, N=~(4-1)&0xFF, D=~4&0xFF
  return { (2U << 12) | (0U << 8) | 23U, 1U, 0xFCU, 0xFBU, 400000U };
}

// Compute TLMM SDC2_HDRV_PULL_CTL (0xdd000) for TB323FU (patch 0215: 6 mA on clk/cmd/data).
// Bit layout from pinctrl-kaanapali.c:
//   clk:  pull[15:14], drv[8:6]
//   cmd:  pull[12:11], drv[5:3]
//   data: pull[10:9],  drv[2:0]
// QCOM pull encoding: 0=NO_PULL, 1=PULL_DOWN, 2=KEEPER, 3=PULL_UP.
// QCOM drive encoding: (mA / 2) - 1 -> 6 mA = 2.
static inline uint32_t formatSdc2PadReg(uint32_t cur, uint32_t driveMa = 6U) {
  uint32_t drv = (driveMa >= 2U && driveMa <= 16U) ? ((driveMa / 2U) - 1U) : 2U;
  uint32_t mask = (3U << 14) | (3U << 11) | (3U << 9) | (7U << 6) | (7U << 3) | 7U;
  uint32_t val = (0U << 14) | (3U << 11) | (3U << 9) | (drv << 6) | (drv << 3) | drv;
  return (cur & ~mask) | val;
}

// Decode 512-byte sector count from SDHCI R2 CSD response (RESP0..RESP3, shifted right by 8 bits
// relative to SD spec CSD[127:0] because SDHCI drops the trailing 8-bit CRC+stop byte).
static inline uint64_t parseCsdCapacityBlocks(const uint32_t resp[4]) {
  const uint32_t csdStruct = (resp[3] >> 22) & 0x3U;
  if (csdStruct == 1U) {
    const uint64_t cSize = (resp[1] >> 8) & 0x3FFFFFU;
    return (cSize + 1ULL) * 1024ULL;
  }
  if (csdStruct == 0U) {
    const uint32_t readBlLen = (resp[2] >> 8) & 0xFU;
    const uint32_t cSize = ((resp[2] & 0x3U) << 10) | ((resp[1] >> 22) & 0x3FFU);
    const uint32_t cSizeMult = (resp[1] >> 7) & 0x7U;
    if (readBlLen > 11U) return 0ULL;
    const uint64_t bytes = (static_cast<uint64_t>(cSize) + 1ULL) << (cSizeMult + 2U + readBlLen);
    return bytes / 512ULL;
  }
  return 0ULL;
}

// CMD6 Switch Function arguments (SD Spec v3.01 §4.3.10)
constexpr uint32_t kCmd6CheckHsArg = 0x00FFFFF1U;
constexpr uint32_t kCmd6SwitchHsArg = 0x80FFFFF1U;
constexpr uint32_t kCmd6CheckSdr104Arg = 0x00FFFFF3U;
constexpr uint32_t kCmd6SwitchSdr104Arg = 0x80FFFFF3U;

// R1 card status error mask and state helpers
constexpr uint32_t kR1ReadyForData = 1U << 8;
constexpr uint32_t kR1ErrorMask = 0xFDF90008U;

static inline bool isCardReadyForData(uint32_t r1Status) {
  const uint32_t state = (r1Status >> 9) & 0x0FU;
  return ((r1Status & kR1ReadyForData) != 0U) && (state == 4U);
}

static inline bool parseCmd6HighSpeedSupported(const uint8_t status[64]) {
  return ((status[13] & 0x02U) != 0U) && ((status[16] & 0x0FU) == 1U);
}

static inline bool parseCmd6HighSpeedSwitched(const uint8_t status[64]) {
  return (status[16] & 0x0FU) == 1U;
}

static inline bool parseCmd6Sdr104Supported(const uint8_t status[64]) {
  return ((status[13] & 0x08U) != 0U) && ((status[16] & 0x0FU) == 3U);
}

static inline bool parseCmd6Sdr104Switched(const uint8_t status[64]) {
  return (status[16] & 0x0FU) == 3U;
}

// SD Physical Layer Spec v3.01 Table 4-2 4-bit CMD19 tuning block (64 bytes)
static constexpr uint8_t kTuningBlock64[64] = {
  0xff, 0x0f, 0xff, 0x00, 0xff, 0xcc, 0xc3, 0xcc,
  0xc3, 0x3c, 0xcc, 0xff, 0xfe, 0xff, 0xfe, 0xef,
  0xff, 0xdf, 0xff, 0xdd, 0xff, 0xfb, 0xff, 0xfb,
  0xbf, 0xff, 0x7f, 0xff, 0x77, 0xf7, 0xbd, 0xef,
  0xff, 0xf0, 0xff, 0xf0, 0x0f, 0xfc, 0xcc, 0x3c,
  0xcc, 0x33, 0xcc, 0xcf, 0xff, 0xef, 0xff, 0xee,
  0xff, 0xfd, 0xff, 0xfd, 0xdf, 0xff, 0xbf, 0xff,
  0xbb, 0xff, 0xf7, 0xff, 0xf7, 0x7f, 0x7b, 0xde,
};

// Qualcomm SDCC DLL Gray-coded phase table (sdhci-msm.c)
static constexpr uint8_t kDllGrayPhase[16] = {
  0x0, 0x1, 0x3, 0x2, 0x6, 0x7, 0x5, 0x4,
  0xc, 0xd, 0xf, 0xe, 0xa, 0xb, 0x9, 0x8,
};

// Select optimal DLL phase from a 16-bit pass bitmask (cyclic wrap-around merge, 3/4 point
// of longest contiguous window, matching sdhci-msm.c msm_find_most_appropriate_phase).
// Returns 0..15 or -1 if no valid phase exists.
static inline int selectBestDllPhase(uint16_t validMask) {
  if (validMask == 0U) return -1;
  if (validMask == 0xFFFFU) return 11; // all 16 pass -> 3/4 point (16*3/4 - 1 = 11)
  int bestStart = -1;
  int bestLen = 0;
  for (int start = 0; start < 16; ++start) {
    if (((validMask >> start) & 1U) == 0U) continue;
    const int prev = (start + 15) & 15;
    if (((validMask >> prev) & 1U) != 0U) continue; // not start of a contiguous run
    int len = 0;
    while (len < 16 && (((validMask >> ((start + len) & 15)) & 1U) != 0U)) {
      len++;
    }
    if (len > bestLen) {
      bestLen = len;
      bestStart = start;
    }
  }
  if (bestStart < 0 || bestLen == 0) return -1;
  int offset = (bestLen * 3) / 4;
  if (offset > 0) offset--;
  return (bestStart + offset) & 15;
}

// Extract 5-char ASCII Product Name (PNM) and 8-bit Manufacturer ID (MID) from SDHCI R2 CID.
static inline void parseCidInfo(const uint32_t resp[4], uint8_t *midOut, char pnmOut[6]) {
  if (midOut) *midOut = static_cast<uint8_t>((resp[3] >> 16) & 0xFFU);
  if (pnmOut) {
    const uint8_t raw[5] = {
      static_cast<uint8_t>((resp[2] >> 24) & 0xFFU),
      static_cast<uint8_t>((resp[2] >> 16) & 0xFFU),
      static_cast<uint8_t>((resp[2] >> 8) & 0xFFU),
      static_cast<uint8_t>(resp[2] & 0xFFU),
      static_cast<uint8_t>((resp[1] >> 24) & 0xFFU),
    };
    for (unsigned i = 0; i < 5; ++i) {
      pnmOut[i] = (raw[i] >= 0x20U && raw[i] <= 0x7EU) ? static_cast<char>(raw[i]) : '?';
    }
    pnmOut[5] = '\0';
  }
}

} // namespace baldurSdhci
