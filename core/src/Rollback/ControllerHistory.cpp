// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "BrawlOnline/Rollback/ControllerHistory.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>

#include "Common/FloatUtils.h"
#include "Common/Hash.h"
#include "Common/Swap.h"
#include "Core/Brawlback/include/brawlback-common/BrawlbackConstants.h"
#include "Core/HW/Memmap.h"
#include "Core/System.h"

namespace Gprb::ControllerHistory
{
namespace
{
// Adapted from Neon's v29d. The game may ignore an input now but remember its edges,
// flick counters and trigger values. Only repair a complete correction while its last
// frame is still live. A partial skip uses the session's read-only comparison instead.
constexpr size_t INPUT_SIZE = Addr::PAD_STRIDE;
constexpr size_t HISTORY_SIZE = MAX_ROLLBACK_FRAMES + 1;

struct OnlinePortState
{
  u32 status = UINT32_MAX;
  u32 hitlag = UINT32_MAX;
  u32 hitstun = 0;
  u32 situation = UINT32_MAX;
  u8 instance_count = 0;
  u32 ctrl_mod = 0;
  u32 la_basic = 0;
  u32 la_float = 0;
  float facing = 1.0f;
  u8 substick_smash_frames = 0;
  u32 iasa_groups_mask = 0xFFFFFFFFu;  // conservative default: assume interruptible unless proven 0
  u16 hs_mask_always =
      0;  // binding-verified from live g_PadConfig: only Attack(0)/Taunt(>=10) physical bits
  u16 hs_mask_nometeor =
      0;  // binding-verified from live g_PadConfig: + Special(1)/Jump(2) physical bits
  u8 xf_hold = 0, xf_aa = 254, xf_ab = 0, xf_ae = 254, xf_af = 0, xf_b2 = 254, xf_b3 = 0;
  u8 yf_ac = 254, yf_ad = 0, yf_b0 = 254, yf_b1 = 0, yf_b4 = 254, yf_b5 = 0;
  u32 entry_addr = 0;
  u32 m_button = 0;
  std::array<u8, 34> tc{};  // full soControllerImpl::m_triggerData[17] (34 bytes at cb+0x88)
  std::array<u8, 12> pad_cfg{};
  bool has_pad_cfg = false;
  float anim_frame = 0.0f;

  float stick_x = 0.0f;  // live soControllerImpl::m_mainStick.m_now.m_x (cb+0x38)
  float stick_y = 0.0f;  // live soControllerImpl::m_mainStick.m_now.m_y (cb+0x3C)
  float raw_cap_stick_x = 0.0f, raw_cap_stick_y = 0.0f;  // immutable pre-patch capture
  u32 raw_cap_m_button = 0;                              // immutable pre-patch capture
  u8 ctrl_is_off = 255;  // soControllerImpl::m_isOff (cb+0xB9): 0=on, 1=off, 255=unknown

  u16 ucf_hold = 0;         // exact 16-bit gecko_80554E20 counter at cb+0x28..0x29
  u8 flick_bonus = 254;     // soControllerImpl::m_flickBonus (cb+0xB6)
  u8 flick_bonus_lr = 254;  // soControllerImpl::m_flickBonusLr (cb+0xB7)
  bool clatter_ok = false;
  bool clatter_active = true;  // fail closed
  bool link_ctrl_ok = false;
  bool link_ctrl_active =
      true;  // fail closed: any child with soLinkConnection::Attribute(4) (getLinkController)
  bool articles_ok = false;
  u32 articles_count = 1;  // fail closed
  // Other sources of input reads while the fighter cannot act.
  bool ground_ok = false;
  u8 ground_correct_kind = 3;  // fail closed as Ottotto
  u8 ground_cliff_check = 1;   // fail closed as Cliff_Check_Always
  float floor_edge_dist =
      0.0f;  // fail closed: 0.0f = at edge; >0 = distance to nearest Touch_Down segment endpoint
  bool floor_cliff_flag = true;     // fail closed
  bool g0_has_cliff_catch = false;  // true if live group-0 has enabled target 124 (CliffCatch)
  bool kinetic_ok = false;
  bool kin_reads_stick = true;  // fail closed
  bool psa_ok = false;
  u8 psa_input_mask = 0x07;  // bit0=BTN, bit1=STICK, bit2=CSTICK (fail closed)
};

constexpr u8 PSA_READS_BTN = 0x01;
constexpr u8 PSA_READS_STICK = 0x02;
constexpr u8 PSA_READS_CS = 0x04;

struct GuestLiveConsts
{
  bool main_ok = false;
  float main_mult = 0.0f;
  float main_max = 0.0f;
  float main_min = 0.0f;
  float main_dead = 0.0f;
  float main_radius = 0.0f;
  bool flick_ok = false;
  float flick_pos = 0.0f;
  float flick_neg = 0.0f;
  float flick_bonus_sq = 0.0f;
  bool param_ok = false;
  float tap_jump_y = 0.0f;
  float crouch_y = 0.0f;
  bool cstick_ok = false;
  int cstick_r2 = 0;
  bool hook_consts_ok = false;
  float trig_max_f = 0.0f;
  float trig_min_f = 0.0f;
  float cstick_scale_f = 0.0f;
  int trig_shield_raw = 0;
  bool btn_masks_ok = false;
  std::array<u32, 17> btn_masks{};
};
enum class MainStickKind : u8
{
  Unknown = 0,
  StockRect = 1,
  CircularHook = 2
};
enum class TrigKind : u8
{
  Unknown = 0,
  StockUnused = 1,
  OpVarHook = 2
};
enum class CStickKind : u8
{
  Unknown = 0,
  StockTwoZone = 1,
  SingleZoneHook = 2
};
enum class ButtonKind : u8
{
  Unknown = 0,
  StockPrev = 1,
  RawNewPhysHook = 2
};
enum class UcfKind : u8
{
  Unknown = 0,
  None = 1,
  Counter16Hook = 2
};

struct GuestControllerCaps
{
  MainStickKind main_stick = MainStickKind::Unknown;
  TrigKind trig = TrigKind::Unknown;
  CStickKind cstick = CStickKind::Unknown;
  ButtonKind button = ButtonKind::Unknown;
  UcfKind ucf = UcfKind::Unknown;
  bool buf_safe = false;
  bool operator==(const GuestControllerCaps&) const = default;
  bool AllKnown() const
  {
    return main_stick != MainStickKind::Unknown && trig != TrigKind::Unknown &&
           cstick != CStickKind::Unknown && button != ButtonKind::Unknown &&
           ucf != UcfKind::Unknown;
  }
};

struct OnlineFrameState
{
  s64 frame = -1;
  GuestControllerCaps caps{};
  std::array<bool, 4> pad_cfg_ok{};
  std::array<std::array<u8, 2>, 4> pad_cfg_lr{};
  std::array<u8, 4> pad_cfg_cstick{};
  GuestLiveConsts rc{};
  std::array<OnlinePortState, 4> ports{};
};
std::array<OnlineFrameState, HISTORY_SIZE> online_states{};

// End-to-end ftEntryManager -> controller port mapping (never assumes entry_index == port).
std::optional<u32> FindFighterEntryForPort(const Guest& g, u32 port)
{
  if (port >= 4u)
    return std::nullopt;
  const auto entries = g.Ptr32(0x80624780u);
  const auto count_opt = g.U32(0x80624784u);
  if (!entries || !count_opt)
    return std::nullopt;
  const u32 count = std::min<u32>(*count_opt, 16u);
  u32 found = 0;
  int matches = 0;
  for (u32 i = 0; i < count; ++i)
  {
    const u32 e = *entries + i * 0x244u;
    const auto owner = g.U32(e + 0x28u);
    const auto pno = g.U32(e + 0x58u);
    if (owner && *owner != 0u && pno && *pno == port)
    {
      found = e;
      ++matches;
    }
  }
  if (matches != 1)
    return std::nullopt;
  return found;
}

std::optional<float> ReadFiniteF32(const Guest& g, u32 addr, float lo, float hi)
{
  const auto raw = g.U32(addr);
  if (!raw)
    return std::nullopt;
  const float v = std::bit_cast<float>(*raw);
  if (!std::isfinite(v) || v < lo || v > hi)
    return std::nullopt;
  return v;
}

std::optional<float> DecodeLisOriF32(const Guest& g, u32 addr, bool has_ori, float lo, float hi)
{
  const auto w0 = g.U32(addr);
  if (!w0 || (*w0 >> 26) != 15u)
    return std::nullopt;
  u32 bits = (*w0 & 0xFFFFu) << 16;
  if (has_ori)
  {
    const auto w1 = g.U32(addr + 4u);
    if (!w1 || (*w1 >> 26) != 24u)
      return std::nullopt;
    bits |= (*w1 & 0xFFFFu);
  }
  const float v = std::bit_cast<float>(bits);
  if (!std::isfinite(v) || v < lo || v > hi)
    return std::nullopt;
  return v;
}

void CaptureGuestLiveConsts(const Guest& g, GuestLiveConsts& rc)
{
  const auto m_mult = ReadFiniteF32(g, 0x805A17FCu, 0.001f, 0.1f);
  const auto m_max = ReadFiniteF32(g, 0x805A1800u, 0.5f, 2.0f);
  const auto m_min = ReadFiniteF32(g, 0x805A1804u, -2.0f, -0.5f);
  const auto m_dead = ReadFiniteF32(g, 0x805A1808u, 0.0f, 0.9f);
  const auto m_rad = ReadFiniteF32(g, 0x805A2CECu, 50.0f, 128.0f);
  if (m_mult && m_max && m_min && m_dead && m_rad)
  {
    rc.main_mult = *m_mult;
    rc.main_max = *m_max;
    rc.main_min = *m_min;
    rc.main_dead = *m_dead;
    rc.main_radius = *m_rad;
    rc.main_ok = true;
  }
  const auto f_pos = ReadFiniteF32(g, 0x80AD7528u, 0.05f, 0.95f);
  const auto f_neg = ReadFiniteF32(g, 0x80AD752Cu, -0.95f, -0.05f);
  const auto f_bsq = ReadFiniteF32(g, 0x80AD7530u, 0.01f, 0.95f);
  if (f_pos && f_neg && f_bsq)
  {
    rc.flick_pos = *f_pos;
    rc.flick_neg = *f_neg;
    rc.flick_bonus_sq = *f_bsq;
    rc.flick_ok = true;
  }
  const auto tj_y = ReadFiniteF32(g, 0x80B88350u, 0.30f, 0.99f);
  const auto cr_y = ReadFiniteF32(g, 0x80B8835Cu, 0.30f, 0.99f);
  if (tj_y && cr_y)
  {
    rc.tap_jump_y = *tj_y;
    rc.crouch_y = *cr_y;
    rc.param_ok = true;
  }
  if (const auto cs_op = g.U32(0x80048BD0u))
  {
    if ((*cs_op & 0xFFFF0000u) == 0x2C1D0000u)
    {
      const int r2 = static_cast<s16>(*cs_op & 0xFFFFu);
      if (r2 >= 20 && r2 <= 16384)
      {
        rc.cstick_r2 = r2;
        rc.cstick_ok = true;
      }
    }
  }
  if (const auto op_var = g.U32(0x80913190u))
  {
    if ((*op_var >> 26) == 18u && (*op_var & 3u) == 0u)
    {
      s32 li = static_cast<s32>(*op_var & 0x03FFFFFCu);
      if (li & 0x02000000)
        li -= 0x04000000;
      const u32 opv_base = static_cast<u32>(static_cast<s64>(0x80913190u) + li);
      const auto t_max = DecodeLisOriF32(g, opv_base + 0x194u, false, 50.0f, 255.0f);
      const auto c_scl = DecodeLisOriF32(g, opv_base + 0x274u, true, 0.001f, 0.1f);
      const auto t_min = DecodeLisOriF32(g, opv_base + 0x314u, true, 0.05f, 0.95f);
      if (t_max && c_scl && t_min)
      {
        rc.trig_max_f = *t_max;
        rc.cstick_scale_f = *c_scl;
        rc.trig_min_f = *t_min;
        const s32 t_min_bits = static_cast<s32>(std::bit_cast<u32>(*t_min));
        int shield_raw = 256;
        for (int raw = 0; raw <= 255; ++raw)
        {
          const float clamped = std::min(static_cast<float>(raw), *t_max);
          const float ratio =
              static_cast<float>(static_cast<double>(clamped) / static_cast<double>(*t_max));
          if (static_cast<s32>(std::bit_cast<u32>(ratio)) >= t_min_bits)
          {
            shield_raw = raw;
            break;
          }
        }
        rc.trig_shield_raw = shield_raw;
        rc.hook_consts_ok = (rc.trig_shield_raw >= 1 && rc.trig_shield_raw <= 255);
      }
    }
  }
  bool masks_ok = true;
  for (u32 i = 0; i < 17u; ++i)
  {
    const auto mv = g.U32(0x80AD74DCu + i * 4u);
    if (!mv)
    {
      masks_ok = false;
      break;
    }
    rc.btn_masks[i] = *mv;
  }
  if (masks_ok && rc.btn_masks[0] != 0u && rc.btn_masks[1] != 0u && rc.btn_masks[2] != 0u &&
      rc.btn_masks[3] != 0u)
    rc.btn_masks_ok = true;
}

// Memoized O(1) live PSA bytecode scanner (Brawl universal acAnimCmdConv[] stream):
// Scans static fighter PSA scripts in guest RAM (ActionMain + SubactionMain) to detect any
// button, stick, C-stick, or IC-* controller variable reads.
struct PsaScanCacheEntry
{
  u32 addr = 0;
  u32 word0 = 0;
  u8 mask = 0;
  bool valid = false;
};
std::array<PsaScanCacheEntry, 512> psa_scan_cache{};

// Cycle-aware bounded PSA control-flow graph scanner:
// Distinguishes verified fully-explored cycles (e.g. InfiniteLoop/AltSubactionOther Goto
// back-edges) from unresolved control flow (Switch, non-constant/invalid target,
// visited/worklist/budget overflow -> fail closed 0x07).
u8 ScanPsaStreamUncached(const Guest& g, u32 start_addr, int& budget)
{
  constexpr u8 FAIL_CLOSED = PSA_READS_BTN | PSA_READS_STICK | PSA_READS_CS;
  if (start_addr == 0u)
    return 0u;
  auto valid_psa_ptr = [](u32 a) -> bool {
    return (a >= 0x80000000u && a < 0x81800000u) || (a >= 0x90000000u && a < 0x93800000u);
  };
  auto scan_ic_args = [&](u32 args_ptr, u32 argn, u8& m) -> bool {
    if (argn == 0u)
      return true;
    if (!valid_psa_ptr(args_ptr))
      return false;
    const u32 max_a = std::min<u32>(argn, 8u);
    for (u32 ai = 0; ai < max_a; ++ai)
    {
      const auto a_t = g.U32(args_ptr + ai * 8u);
      const auto a_d = g.U32(args_ptr + ai * 8u + 4u);
      if (!a_t || !a_d)
        return false;
      if (*a_t == 5u)
      {
        const u32 mem_type = (*a_d >> 28) & 0xFu;
        const u32 var_id = *a_d & 0x00FFFFFFu;
        if (mem_type == 0u)
        {
          if ((var_id >= 1010u && var_id <= 1028u) || (var_id >= 21001u && var_id <= 21008u) ||
              (var_id >= 21019u && var_id <= 21021u))
            m |= PSA_READS_STICK;
          else if (var_id >= 21009u && var_id <= 21018u)
            m |= PSA_READS_BTN;
        }
      }
    }
    return true;
  };

  constexpr size_t MAX_VISITED = 128;
  constexpr size_t MAX_WORK = 32;
  u32 visited[MAX_VISITED];
  size_t n_vis = 0;
  u32 work[MAX_WORK];
  size_t n_work = 0;
  auto is_visited = [&](u32 a) -> bool {
    for (size_t i = 0; i < n_vis; ++i)
      if (visited[i] == a)
        return true;
    return false;
  };
  work[n_work++] = start_addr;
  u8 mask = 0u;

  while (n_work > 0)
  {
    u32 addr = work[--n_work];
    if (addr == 0u || is_visited(addr))
      continue;
    if (!valid_psa_ptr(addr))
      return FAIL_CLOSED;
    while (true)
    {
      if (is_visited(addr))
        break;  // verified explored cycle edge
      if (n_vis >= MAX_VISITED || budget <= 0)
        return FAIL_CLOSED;  // unresolved graph size/budget
      visited[n_vis++] = addr;
      --budget;
      const auto w0 = g.U32(addr);
      const auto w1 = g.U32(addr + 4u);
      if (!w0 || !w1)
        return FAIL_CLOSED;
      const u8 grp = static_cast<u8>((*w0 >> 24) & 0xFFu);
      const u8 typ = static_cast<u8>((*w0 >> 16) & 0xFFu);
      const u8 argn = static_cast<u8>((*w0 >> 8) & 0xFFu);
      const u32 args_ptr = *w1;
      if (grp == 0u && (typ == 0u || typ == 8u))
        break;                                    // End or Return
      if (grp == 0u && (typ == 7u || typ == 9u))  // Subroutine Call or Goto Jump
      {
        if (argn < 1u || !valid_psa_ptr(args_ptr))
          return FAIL_CLOSED;
        const auto at = g.U32(args_ptr);
        const auto ad = g.U32(args_ptr + 4u);
        if (!at || !ad || (*at != 2u && *at != 0u) || !valid_psa_ptr(*ad))
          return FAIL_CLOSED;
        if (!is_visited(*ad))
        {
          if (n_work >= MAX_WORK)
            return FAIL_CLOSED;
          work[n_work++] = *ad;
        }
        if (typ == 9u)
          break;  // unconditional Goto
      }
      else if (grp == 0u && typ == 0x10u)  // Inline Switch(kind, ...): only allow proven
                                           // controller-free kinds 1000/1001
      {
        if (argn < 1u || !valid_psa_ptr(args_ptr))
          return FAIL_CLOSED;
        const auto kt = g.U32(args_ptr);
        const auto kd = g.U32(args_ptr + 4u);
        if (!kt || !kd || *kt != 0u || (*kd != 1000u && *kd != 1001u))
          return FAIL_CLOSED;
      }
      else if ((grp == 0u && (typ == 0x0Au || typ == 0x0Bu || typ == 0x0Cu || typ == 0x0Du)) ||
               (grp == 2u && (typ == 0x01u || typ == 0x04u)))
      {
        // If / And / Or / ElseIf / ChangeAction / AdditionalChangeActionReq
        if (argn >= 1u && args_ptr != 0u)
        {
          if (!valid_psa_ptr(args_ptr))
            return FAIL_CLOSED;
          const u32 req_idx = (grp == 2u && typ == 1u) ? 1u : 0u;
          if (req_idx < argn)
          {
            const auto rd = g.U32(args_ptr + req_idx * 8u + 4u);
            if (!rd)
              return FAIL_CLOSED;
            const u32 req = *rd & 0x7FFFFFFFu;
            // Exact RSBE01 soGeneralTermDisideModuleImpl jump-table (0x80AE7DB0) controller
            // requirements: 0x2D..0x35 access ControllerModule (mods+0x5C); 0x36=Motion,
            // 0x37=Damage, 0x38=Link, 0x39=Posture. 0x4D..0x51 = extended SDI/Shield/Taunt
            // requirements; 0x0F / 0x2710..0x2740 = transition/custom checks.
            if (req >= 0x2Du && req <= 0x2Fu)
              mask |= (PSA_READS_BTN | PSA_READS_STICK);
            else if ((req >= 0x30u && req <= 0x33u) || (req >= 0x4Eu && req <= 0x51u))
              mask |= PSA_READS_BTN;
            else if (req == 0x34u || req == 0x35u || req == 0x4Du)
              mask |= PSA_READS_STICK;
            else if (req == 0x0Fu || (req >= 0x2710u && req <= 0x2740u))
              mask |= (PSA_READS_BTN | PSA_READS_STICK);
            if (!scan_ic_args(args_ptr, argn, mask))
              return FAIL_CLOSED;
          }
        }
      }
      else if (grp == 0x12u && argn >= 1u && args_ptr != 0u)
      {
        // Variable arithmetic/set/copy opcodes may read IC controller variables directly
        if (!scan_ic_args(args_ptr, argn, mask))
          return FAIL_CLOSED;
      }
      addr += 8u;
    }
  }
  return mask;
}

// Evaluates Brawl's own 3-insn virtual soArray<T>::size() at vt0[5]
std::optional<u32> EvalSoArraySize(const Guest& g, u32 arr_ptr)
{
  const auto vt0 = g.Ptr32(arr_ptr);
  if (!vt0)
    return std::nullopt;
  const auto fn = g.U32(*vt0 + 5u * 4u);
  if (!fn || *fn < 0x80000000u || *fn >= 0x93000000u)
    return std::nullopt;
  const auto i0 = g.U32(*fn);
  const auto i1 = g.U32(*fn + 4u);
  const auto i2 = g.U32(*fn + 8u);
  if (i0 && i1 && *i0 == 0x38600000u && *i1 == 0x4E800020u)
    return 0u;
  if (i0 && i1 && i2 && *i0 == 0x80030008u && (*i1 & 0xFC000001u) == 0x54000000u &&
      (*i2 & 0xFFFF07FFu) == 0x7C030670u)
  {
    const auto hdr = g.U32(arr_ptr + 0x08u);
    if (!hdr)
      return std::nullopt;
    const u32 sh = (*i1 >> 11) & 31u;
    const u32 mb = (*i1 >> 6) & 31u;
    const u32 me = (*i1 >> 1) & 31u;
    const u32 sh2 = (*i2 >> 11) & 31u;
    const u32 m_hi = 0xFFFFFFFFu >> mb;
    const u32 m_lo = 0xFFFFFFFFu << (31u - me);
    const u32 mask = (mb <= me) ? (m_hi & m_lo) : (m_hi | m_lo);
    const u32 rot = sh ? ((*hdr << sh) | (*hdr >> (32u - sh))) : *hdr;
    const s32 sz = static_cast<s32>(rot & mask) >> sh2;
    if (sz >= 0 && sz <= 128)
      return static_cast<u32>(sz);
  }
  return std::nullopt;
}

u8 ScanPsaStreamCached(const Guest& g, u32 start_addr)
{
  if (start_addr == 0u)
    return 0u;
  const auto w0 = g.U32(start_addr);
  if (!w0)
    return PSA_READS_BTN | PSA_READS_STICK | PSA_READS_CS;
  const size_t slot = (start_addr >> 3) & (psa_scan_cache.size() - 1u);
  auto& e = psa_scan_cache[slot];
  if (e.valid && e.addr == start_addr && e.word0 == *w0)
    return e.mask;
  int budget = 512;
  const u8 m = ScanPsaStreamUncached(g, start_addr, budget);
  e.addr = start_addr;
  e.word0 = *w0;
  e.mask = m;
  e.valid = true;
  return m;
}

void ReadFrame(Core::System& system, s64 frame)
{
  const Guest g(system.GetMemory());
  auto& st = online_states[static_cast<size_t>(frame) % HISTORY_SIZE];
  st = OnlineFrameState{};
  st.frame = frame;
  // Runtime match-start / per-frame guards (cheap static reads)
  auto crc32_mem = [&](u32 addr, u32 len) -> std::optional<u32> {
    const u8* body = g.Ptr(addr, len);
    if (!body)
      return std::nullopt;
    return Common::ComputeCRC32(body, len);
  };
  auto crc32_u32_push = [](u32& crc, u32 w) {
    const u8 b[4] = {static_cast<u8>(w >> 24), static_cast<u8>(w >> 16), static_cast<u8>(w >> 8),
                     static_cast<u8>(w)};
    for (int i = 0; i < 4; ++i)
    {
      crc ^= b[i];
      for (int k = 0; k < 8; ++k)
        crc = (crc >> 1) ^ (0xEDB88320u & static_cast<u32>(-(static_cast<s32>(crc & 1u))));
    }
  };
  auto decode_b_tgt = [](u32 pc, u32 w) -> std::optional<u32> {
    if ((w >> 26) != 18u || (w & 2u) != 0u)
      return std::nullopt;
    s32 li = static_cast<s32>(w & 0x03FFFFFCu);
    if (li & 0x02000000)
      li -= 0x04000000;
    return static_cast<u32>(static_cast<s64>(pc) + li);
  };
  // Relocation-invariant C2 Gecko hook verifier (follows `b tgt` dynamically from fixed RSBE01 PC;
  // verifies exact return to game_pc+4 and canonicalizes external branch offsets -> the hook can
  // move)
  auto check_c2_hook = [&](u32 game_pc, u32 expected_words, u32 expected_crc,
                           u32* out_tgt = nullptr) -> bool {
    const auto op = g.U32(game_pc);
    if (!op || ((*op >> 26) != 18u) || ((*op & 3u) != 0u))
      return false;
    const auto tgt_opt = decode_b_tgt(game_pc, *op);
    if (!tgt_opt || *tgt_opt < 0x80500000u || *tgt_opt >= 0x805A0000u)
      return false;
    const u32 tgt = *tgt_opt;
    const u8* raw = g.Ptr(tgt, expected_words * 4u);
    if (!raw)
      return false;
    const u32 lo = tgt, hi = tgt + expected_words * 4u;
    u32 crc = 0xFFFFFFFFu;
    for (u32 i = 0; i < expected_words; ++i)
    {
      u32 w_be = 0;
      std::memcpy(&w_be, raw + i * 4u, 4);
      const u32 w = Common::swap32(w_be);
      const u32 pc = tgt + i * 4u;
      const auto bt = decode_b_tgt(pc, w);
      if (i + 1u == expected_words)
      {
        if ((w & 3u) != 0u || !bt || *bt != game_pc + 4u)
          return false;
      }
      else if (bt && (w & 3u) == 0u && *bt == game_pc + 4u)
      {
        return false;  // unexpected early return before expected_words
      }
      u32 cw = w;
      if (bt && (*bt < lo || *bt >= hi))
      {
        if (*bt >= 0x80500000u && *bt < 0x805A0000u)
          cw = (w & 0xFC000003u) | 0x00500000u;
        else
          cw = (w & 0xFC000003u) ^ *bt;
      }
      crc32_u32_push(crc, cw);
    }
    if ((~crc) != expected_crc)
      return false;
    if (out_tgt)
      *out_tgt = tgt;
    return true;
  };
  auto norm_region_crc = [&](u32 base, u32 nbytes) -> std::optional<u32> {
    const u8* raw = g.Ptr(base, nbytes);
    if (!raw || (nbytes & 3u) != 0u)
      return std::nullopt;
    u32 crc = 0xFFFFFFFFu;
    for (u32 off = 0; off < nbytes; off += 4u)
    {
      u32 w_be = 0;
      std::memcpy(&w_be, raw + off, 4);
      const u32 w = Common::swap32(w_be);
      const auto bt = decode_b_tgt(base + off, w);
      const u32 cw =
          (bt && (w & 3u) == 0u && *bt >= 0x80500000u && *bt < 0x805A0000u) ? 0x48500000u : w;
      crc32_u32_push(crc, cw);
    }
    return ~crc;
  };

  // Detect 6 orthogonal live RSBE01 capabilities
  {
    const bool common_consts_ok = g.U32(0x805A1790u).value_or(0u) == 0x43300000u &&
                                  g.U32(0x805A1794u).value_or(0u) == 0x80000000u &&
                                  g.U32(0x805A17F8u).value_or(1u) == 0x00000000u &&
                                  g.U32(0x805A1800u).value_or(0u) == 0x3F800000u &&
                                  g.U32(0x805A1804u).value_or(0u) == 0xBF800000u &&
                                  g.U32(0x805A1808u).value_or(0u) == 0x3E8F5C29u &&
                                  g.U32(0x805A3778u).value_or(0u) == 0x3F800000u &&
                                  g.U32(0x805A2CECu).value_or(0u) == 0x42C80000u;
    const u32 mult_w = g.U32(0x805A17FCu).value_or(0u);

    // 1. Main-stick clamp capability @ 0x8004819C
    const auto c_main_reg = norm_region_crc(0x8004819Cu, 180u);
    if (common_consts_ok && mult_w == 0x3C292A30u && c_main_reg && *c_main_reg == 0x67F4E55Fu &&
        check_c2_hook(0x8004819Cu, 38u, 0xCAA9876Au))
    {
      st.caps.main_stick = MainStickKind::CircularHook;
    }
    else if (g.U32(0x8004819Cu).value_or(0u) == 0xC0030000u && common_consts_ok &&
             mult_w == 0x3C4CCCCDu && c_main_reg && *c_main_reg == 0xA3B4B4D0u)
    {
      st.caps.main_stick = MainStickKind::StockRect;
    }

    // 2. Analog L/R trigger capability @ 0x80029700 / 0x80029708 / 0x80913190
    if (common_consts_ok && check_c2_hook(0x80029700u, 12u, 0xF2907478u) &&
        check_c2_hook(0x80029708u, 12u, 0x1ACA13FBu) &&
        check_c2_hook(0x80913190u, 226u, 0xCCB799EAu))
    {
      st.caps.trig = TrigKind::OpVarHook;
    }
    else if (g.U32(0x80029700u).value_or(0u) == 0x981F0034u &&
             g.U32(0x80029708u).value_or(0u) == 0x981F0035u &&
             g.U32(0x80913190u).value_or(0u) == 0xD03900DCu)
    {
      const auto c_opv_stock = crc32_mem(0x80913190u, 64u);
      if (c_opv_stock && *c_opv_stock == 0x44721A68u)
        st.caps.trig = TrigKind::StockUnused;
    }

    // 3. C-stick + ASDI capability @ 0x800489A0..+592, 0x80048BD0, 0x80876F18, 0x80876628
    const auto c_sub_reg = norm_region_crc(0x800489A0u, 592u);
    u32 asdi_hook_tgt = 0;
    if (st.caps.trig == TrigKind::OpVarHook && g.U32(0x80048BD0u).value_or(0u) == 0x2C1D09C4u &&
        g.U32(0x80B88350u).value_or(0u) == 0x3F333333u &&
        g.U32(0x80B8835Cu).value_or(0u) == 0x3F28F5C3u && c_sub_reg && *c_sub_reg == 0xE025A9F2u &&
        check_c2_hook(0x800489F8u, 32u, 0x14E19F5Eu) &&
        check_c2_hook(0x80048B74u, 4u, 0x4E6B3A1Eu) &&
        check_c2_hook(0x80048BB0u, 50u, 0x1445F93Fu) &&
        check_c2_hook(0x80048BC4u, 6u, 0xCB5181FDu) &&
        check_c2_hook(0x80048BDCu, 4u, 0x3B096D8Du) &&
        check_c2_hook(0x80876F18u, 8u, 0xBBD3B8B7u, &asdi_hook_tgt) &&
        check_c2_hook(0x80876628u, 12u, 0xD50E35F4u))
    {
      // Decode ASDI helper address dynamically from `lis r0, hi; ori r0, r0, lo` at asdi_hook_tgt +
      // 4/+8
      const auto w_hi = g.U32(asdi_hook_tgt + 4u);
      const auto w_lo = g.U32(asdi_hook_tgt + 8u);
      if (w_hi && w_lo && (*w_hi >> 16) == 0x3C00u && (*w_lo >> 16) == 0x6000u)
      {
        const u32 asdi_fn = ((*w_hi & 0xFFFFu) << 16) | (*w_lo & 0xFFFFu);
        const auto c_asdi = crc32_mem(asdi_fn, 144u);
        if (c_asdi && *c_asdi == 0x971E188Bu)
          st.caps.cstick = CStickKind::SingleZoneHook;
      }
    }
    else if (g.U32(0x80048BD0u).value_or(0u) == 0x2C1D0014u &&
             g.U32(0x80876F18u).value_or(0u) == 0xEC1E07B2u &&
             g.U32(0x80876628u).value_or(0u) == 0xEC1E07B2u)
    {
      if (g.U32(0x800489F8u).value_or(0u) == 0x2C1D09C4u)
      {
        st.caps.cstick = CStickKind::StockTwoZone;
      }
      else if (c_sub_reg && *c_sub_reg == 0x17791A1Bu &&
               check_c2_hook(0x800489F8u, 32u, 0x14E19F5Eu) &&
               check_c2_hook(0x80048B74u, 4u, 0x4E6B3A1Eu) &&
               check_c2_hook(0x80048BC4u, 6u, 0xCB5181FDu) &&
               check_c2_hook(0x80048BDCu, 4u, 0x3B096D8Du))
      {
        st.caps.cstick = CStickKind::StockTwoZone;
      }
    }

    // 4. Button-prev / LA-Basic[85] capability @ 0x80764F14
    if (g.U32(0x80764F14u).value_or(0u) == 0x7F83E378u)
    {
      const auto c_btn_stock = crc32_mem(0x80764F14u, 64u);
      if (c_btn_stock && *c_btn_stock == 0x27C7D8C7u)
        st.caps.button = ButtonKind::StockPrev;
    }
    else if (check_c2_hook(0x80764F14u, 90u, 0xEAD5331Fu) ||
             check_c2_hook(0x80764F14u, 86u, 0x4F18C5C6u))
    {
      st.caps.button = ButtonKind::RawNewPhysHook;
    }

    // 5. UCF 16-bit counter capability @ 0x8083A31C / 0x8083A324
    if (g.U32(0x8083A31Cu).value_or(0u) == 0x7F43D378u &&
        g.U32(0x8083A324u).value_or(0u) == 0x3C6080B8u)
    {
      st.caps.ucf = UcfKind::None;
    }
    else if (check_c2_hook(0x8083A31Cu, 48u, 0xE14E1181u) &&
             check_c2_hook(0x8083A324u, 14u, 0x9B73173Du))
    {
      st.caps.ucf = UcfKind::Counter16Hook;
    }

    // 6. Input buffer capability @ 0x8085B784 (+ per-port live cm+0x15C check below)
    if (g.U32(0x8085B784u).value_or(0u) == 0x4E800421u)
    {
      st.caps.buf_safe = true;  // stock m_triggerData[17] buffer (exact shadow-stepped)
    }
    else if (check_c2_hook(0x8085B784u, 10u, 0x55937983u))
    {
      if (const auto gg = g.Ptr32(Addr::GAME_GLOBAL_PTR))
        if (const auto mm = g.Ptr32(*gg + Addr::GG_MODE_MELEE))
          if (const u8* e5 = g.Ptr(*mm + 0xE5, 1))
            st.caps.buf_safe = ((*e5 & 2) == 0);
    }

    CaptureGuestLiveConsts(g, st.rc);
    for (u32 p = 0; p < 4u; ++p)
    {
      if (const u8* cfg = g.Ptr(0x805B7480u + p * 12u, 12u))
      {
        st.pad_cfg_ok[p] = true;
        st.pad_cfg_lr[p][0] = cfg[0];
        st.pad_cfg_lr[p][1] = cfg[1];
        st.pad_cfg_cstick[p] = cfg[8];
      }
    }
  }
  for (u32 p = 0; p < 4; ++p)
  {
    auto& ps = st.ports[p];
    const auto entry_opt = FindFighterEntryForPort(g, p);
    if (!entry_opt)
      continue;
    const u32 entry = *entry_opt;
    ps.entry_addr = entry;
    const u8* cnt = g.Ptr(entry + 0x08u, 1);
    const u8* act = g.Ptr(entry + 0x0Au, 1);
    if (!cnt || !act)
      continue;
    ps.instance_count = *cnt;
    const auto ftr = g.Ptr32(entry + 0x34u + 8u * (*act));
    if (!ftr)
      continue;
    const auto acc = g.Ptr32(*ftr + 0x60u);
    if (!acc)
      continue;
    const auto mods = g.Ptr32(*acc + 0xD8u);
    if (!mods)
      continue;
    if (const auto sm = g.Ptr32(*mods + 0x70u))
    {
      ps.status = g.U32(*sm + 0x34u).value_or(UINT32_MAX);
      if (const auto tm = g.Ptr32(*sm + 0x2Cu))
        if (const auto tarr = g.Ptr32(*tm + 4u))
          if (const auto tsz = EvalSoArraySize(g, *tarr))
          {
            const u32 ng = std::min<u32>(*tsz, 24u);
            u32 mask = 0;
            bool g_ok = true;
            for (u32 gi = 1u; gi < ng; ++gi)
            {
              // Group 9 = auto ground-touch Wait/Landing; Group 10 = auto m_cancelKind
              // passive/ladder
              if (gi == 9u || gi == 10u)
                continue;
              const u8* gb = g.Ptr(*tarr + 0x0Cu + gi * 0x14u, 1u);
              if (!gb)
              {
                g_ok = false;
                break;
              }
              if (*gb & 0x80u)
                mask |= (1u << gi);
            }
            if (g_ok)
              ps.iasa_groups_mask = mask;
          }
    }
    if (const auto stm = g.Ptr32(*mods + 0x44u))
      ps.hitlag = g.U32(*stm + 0x10u).value_or(UINT32_MAX);
    if (const auto sitm = g.Ptr32(*mods + 0x14u))
      ps.situation = g.U32(*sitm + 0x2Cu).value_or(UINT32_MAX);
    if (const auto cm = g.Ptr32(*mods + 0x5Cu))
    {
      ps.ctrl_mod = *cm;
      if (st.caps.buf_safe && g.U32(0x8085B784u).value_or(0u) != 0x4E800421u &&
          g.U32(*cm + 0x15Cu).value_or(UINT32_MAX) != 0u)
        st.caps.buf_safe = false;
      if (const u8* cb = g.Ptr(*cm, 0xBCu))
      {
        ps.ucf_hold = static_cast<u16>((static_cast<u16>(cb[0x28]) << 8) | cb[0x29]);
        ps.xf_hold = cb[0x29];
        ps.xf_aa = cb[0xAA];
        ps.xf_ab = cb[0xAB];
        ps.xf_ae = cb[0xAE];
        ps.xf_af = cb[0xAF];
        ps.xf_b2 = cb[0xB2];
        ps.xf_b3 = cb[0xB3];
        ps.yf_ac = cb[0xAC];
        ps.yf_ad = cb[0xAD];
        ps.yf_b0 = cb[0xB0];
        ps.yf_b1 = cb[0xB1];
        ps.yf_b4 = cb[0xB4];
        ps.yf_b5 = cb[0xB5];
        ps.flick_bonus = cb[0xB6];
        ps.flick_bonus_lr = cb[0xB7];
        ps.ctrl_is_off = cb[0xB9];
        u32 sx_be = 0, sy_be = 0, mb_be = 0;
        std::memcpy(&sx_be, cb + 0x38, 4);
        std::memcpy(&sy_be, cb + 0x3C, 4);
        std::memcpy(&mb_be, cb + 0x74, 4);
        ps.stick_x = std::bit_cast<float>(Common::swap32(sx_be));
        ps.stick_y = std::bit_cast<float>(Common::swap32(sy_be));
        ps.raw_cap_stick_x = ps.stick_x;
        ps.raw_cap_stick_y = ps.stick_y;
        ps.m_button = Common::swap32(mb_be);
        ps.raw_cap_m_button = ps.m_button;
        std::memcpy(ps.tc.data(), cb + 0x88, 34);
        u32 clat_ptr_be = 0;
        std::memcpy(&clat_ptr_be, cb + 0x10, 4);
        const u32 clat_ptr = Common::swap32(clat_ptr_be);
        if (clat_ptr >= 0x80000000u && clat_ptr < 0x93000000u)
        {
          if (const auto t0 = g.U32(clat_ptr + 0x0Cu))
          {
            if (const auto t1 = g.U32(clat_ptr + 0x20u))
            {
              ps.clatter_ok = true;
              ps.clatter_active =
                  (std::bit_cast<float>(*t0) > 0.0f) || (std::bit_cast<float>(*t1) > 0.0f);
            }
          }
        }
      }
    }
    // Universal linked-controller-reference guard via soLinkModuleImpl (*mods + 0x54u -> m_nodes
    // utList @ +0x14u) Exact mirror of
    // soLinkModuleImpl::chkLinkedAttribute(Attribute_Reference_Parent_Unknown_4 = 4): catches ALL
    // objects calling getLinkController() on this fighter (Pit arrow, Olimar latched Pikmin, Snake
    // C4/Nikita, Zelda Din's Fire, Wario Bike, custom mod guided/latched objects)
    if (const auto lm = g.Ptr32(*mods + 0x54u))
    {
      const auto nlen = g.U32(*lm + 0x1Cu);
      if (nlen && *nlen <= 16u)
      {
        bool l_ok = true;
        bool l_ctrl = false;
        u32 cur = g.Ptr32(*lm + 0x14u).value_or(0u);
        for (u32 ni = 0; ni < *nlen; ++ni)
        {
          if (!cur)
          {
            l_ok = false;
            break;
          }
          const auto conn = g.Ptr32(cur + 0x0Cu);
          if (!conn)
          {
            l_ok = false;
            break;
          }
          const auto w30 = g.U32(*conn + 0x30u);
          if (!w30)
          {
            l_ok = false;
            break;
          }
          // soLinkConnection::m_attribute is top 24 bits (big-endian PPC bitfield u32 m_attribute :
          // 24)
          if (((*w30 >> 8u) & (1u << 4u)) != 0u)
          {
            l_ctrl = true;
            break;
          }
          cur = g.Ptr32(cur + 0x00u).value_or(0u);
        }
        if (l_ok)
        {
          ps.link_ctrl_ok = true;
          ps.link_ctrl_active = l_ctrl;
        }
      }
    }
    // Universal active-article check via soGenerateArticleManageModuleImpl (*mods + 0x84u ->
    // m_articles at +0x2Cu)
    if (const auto am = g.Ptr32(*mods + 0x84u))
    {
      if (const auto art_arr = g.Ptr32(*am + 0x2Cu))
      {
        if (const auto vt0 = g.Ptr32(*art_arr))
        {
          if (const auto fn = g.U32(*vt0 + 5u * 4u))
          {
            if (*fn >= 0x80000000u && *fn < 0x93000000u)
            {
              const auto i0 = g.U32(*fn);
              const auto i1 = g.U32(*fn + 4u);
              const auto i2 = g.U32(*fn + 8u);
              if (i0 && i1 && *i0 == 0x38600000u && *i1 == 0x4E800020u)
              {
                ps.articles_ok = true;
                ps.articles_count = 0;
              }
              else if (i0 && i1 && i2 && *i0 == 0x80030008u && (*i1 & 0xFC000001u) == 0x54000000u &&
                       (*i2 & 0xFFFF07FFu) == 0x7C030670u)
              {
                if (const auto hdr = g.U32(*art_arr + 0x08u))
                {
                  const u32 sh = (*i1 >> 11) & 31u;
                  const u32 mb = (*i1 >> 6) & 31u;
                  const u32 me = (*i1 >> 1) & 31u;
                  const u32 sh2 = (*i2 >> 11) & 31u;
                  const u32 m_hi = 0xFFFFFFFFu >> mb;
                  const u32 m_lo = 0xFFFFFFFFu << (31u - me);
                  const u32 mask = (mb <= me) ? (m_hi & m_lo) : (m_hi | m_lo);
                  const u32 rot = sh ? ((*hdr << sh) | (*hdr >> (32u - sh))) : *hdr;
                  const s32 sz = static_cast<s32>(rot & mask) >> sh2;
                  if (sz >= 0 && sz <= 64)
                  {
                    ps.articles_ok = true;
                    ps.articles_count = static_cast<u32>(sz);
                  }
                }
              }
            }
          }
        }
      }
      else
      {
        ps.articles_ok = true;
        ps.articles_count = 0;
      }
    }
    // Check soGroundShapeImpl::m_correctKind (+0x38) & m_cliffCheck (+0x39)
    if (const auto gm = g.Ptr32(*mods + 0x10u))
    {
      if (const auto gsa = g.Ptr32(*gm + 0x28u))
      {
        if (const u8* sh = g.Ptr(*gsa + 0x0Cu + 0x38u, 2u))
        {
          ps.ground_correct_kind = sh[0];
          ps.ground_cliff_check = sh[1];
          ps.ground_ok = true;
        }
        // Compute live distance to current Touch_Down floor-segment endpoints via grCollStatus
        // (*gsa+0x10)
        if (const auto cs = g.Ptr32(*gsa + 0x10u))
        {
          const u8* fl = g.Ptr(*cs + 0x71u, 2u);
          const auto dx_u = g.U32(*cs + 0xACu);
          const auto line =
              g.Ptr32(*cs + 0x104u);  // m_collLineWorkArray[Touch_Down=3].m_collisionLine
          const auto joint =
              g.Ptr32(*cs + 0x108u);  // m_collLineWorkArray[Touch_Down=3].m_collisionJoint
          if (fl && dx_u && line && joint)
          {
            const bool cliff_flag =
                ((fl[0] & 0x08u) != 0u) ||
                ((fl[1] & 0x06u) != 0u);  // cliffCheckOn | missStepR | missStepL
            const float dx = std::bit_cast<float>(*dx_u);
            const auto lpts = g.U32(*line);
            const auto vtx = g.Ptr32(*joint + 60u);
            if (!cliff_flag && std::isfinite(dx) && lpts && vtx)
            {
              const s16 i0 = static_cast<s16>((*lpts >> 16) & 0xFFFFu);
              const s16 i1 = static_cast<s16>(*lpts & 0xFFFFu);
              if (i0 >= 0 && i1 >= 0 && i0 < 4096 && i1 < 4096)
              {
                const auto x0_u = g.U32(*vtx + static_cast<u32>(i0) * 16u);
                const auto x1_u = g.U32(*vtx + static_cast<u32>(i1) * 16u);
                if (x0_u && x1_u)
                {
                  const float x0 = std::bit_cast<float>(*x0_u);
                  const float x1 = std::bit_cast<float>(*x1_u);
                  if (std::isfinite(x0) && std::isfinite(x1))
                  {
                    const float lo = std::min(x0, x1);
                    const float hi = std::max(x0, x1);
                    ps.floor_cliff_flag = false;
                    ps.floor_edge_dist = std::min(dx - lo, hi - dx);
                  }
                }
              }
            }
          }
        }
      }
    }
    // Check soKineticModuleImpl CONTROL(id=2) isEnable & MOTION(id=3) mode in {7,12}
    if (const auto km = g.Ptr32(*mods + 0x7Cu))
    {
      if (const auto kem = g.Ptr32(*km + 0x14u))
      {
        bool k_reads = false;
        bool found_any = false;
        for (u32 ki = 0; ki < 10u; ++ki)
        {
          const auto eptr = g.U32(*kem + 0x1Cu + ki * 12u);
          const auto eid_opt = g.U32(*kem + 0x1Cu + ki * 12u + 4u);
          if (!eptr || !eid_opt)
            break;
          if (!(*eptr >= 0x80000000u && *eptr < 0x93800000u))
            break;
          const s32 eid = static_cast<s32>(*eid_opt);
          if (eid < 0 || eid > 16)
            break;
          found_any = true;
          const u8* en_b = g.Ptr(*eptr + 5u, 1u);
          if (!en_b)
          {
            k_reads = true;
            break;
          }
          const bool enabled = ((*en_b & 0x80u) != 0u);
          if (eid == 2 && enabled)
            k_reads = true;         // FT_KINETIC_ENERGY_ID_CONTROL
          if (eid == 3 && enabled)  // FT_KINETIC_ENERGY_ID_MOTION
          {
            const auto mmode = g.U32(*eptr + 0x34u);
            if (!mmode || *mmode == 7u || *mmode == 12u)
              k_reads = true;
          }
        }
        if (found_any)
        {
          ps.kin_reads_stick = k_reads;
          ps.kinetic_ok = true;
        }
      }
    }
    // Check the soAnimCmdModuleImpl PSA scanner across all 11 soAnimCmdControlUnitKind threads
    // (ActionMain, SubactionMain, SubactionGfx, SubactionSfx, SubactionOther, AltSubaction*,
    // InfiniteLoop, ActionHidden)
    if (const auto acm = g.Ptr32(*mods + 0x6Cu))
    {
      if (const auto cu = g.Ptr32(*acm + 0x20u))
      {
        u8 pmask = 0u;
        bool ok_p = true;
        for (u32 ui = 0; ui < 11u; ++ui)
        {
          const auto ip = g.Ptr32(*cu + 0x1Cu + ui * 16u);
          if (!ip)
          {
            if (ui < 5u)
            {
              ok_p = false;
              break;
            }
            continue;
          }
          const auto cur_cmd = g.U32(*ip + 0x0Cu);
          if (!cur_cmd)
          {
            if (ui < 5u)
            {
              ok_p = false;
              break;
            }
            continue;
          }
          if (*cur_cmd != 0u)
          {
            pmask |= ScanPsaStreamCached(g, *cur_cmd);
            // If currently inside a Loop/Call stack (acCmdInterpreter::m_stack @ ip+0x20),
            // also scan any active Loop/ReturnAddress pointers on the stack
            if (const auto stk = g.Ptr32(*ip + 0x20u))
            {
              // soArrayVector<acCmdInterpreterStackData, 8>: hdr @ +0x08 (size in top bits),
              // elem[0] @ +0x0C, stride 0x14 StackData: kind(+0), intData(+4), boolData(+8),
              // addressData(+0xC), floatData(+0x10)
              for (u32 si = 0; si < 4u; ++si)
              {
                const auto sk = g.U32(*stk + 0x0Cu + si * 0x14u);
                const auto sa = g.U32(*stk + 0x0Cu + si * 0x14u + 0x0Cu);
                if (!sk || !sa)
                  break;
                if (*sk == 2u || *sk == 3u || *sk == 6u)  // Loop(2), ReturnAddress(3), While(6)
                {
                  if ((*sa >= 0x80000000u && *sa < 0x81800000u) ||
                      (*sa >= 0x90000000u && *sa < 0x93800000u))
                    pmask |= ScanPsaStreamCached(g, *sa);
                }
              }
            }
          }
        }
        // Also inspect LIVE enabled soTransitionTerm entries in group 0 (tarr + 0x0C -> g0_arr @
        // tarr + 0x18) Captures ONLY actually-registered active ChangeAction transitions (zero
        // untaken ActionMain If branches).
        if (ok_p)
        {
          bool g0_ok = false;
          if (const auto sm = g.Ptr32(*mods + 0x70u))
            if (const auto tm = g.Ptr32(*sm + 0x2Cu))
              if (const auto tarr = g.Ptr32(*tm + 4u))
                if (const auto g0_arr = g.Ptr32(*tarr + 0x18u))
                  if (const auto g0_sz = EvalSoArraySize(g, *g0_arr))
                  {
                    g0_ok = true;
                    const u32 n = std::min<u32>(*g0_sz, 32u);
                    for (u32 ti = 0; ti < n; ++ti)
                    {
                      const auto w0 = g.U32(*g0_arr + 0x0Cu + ti * 16u);
                      if (!w0)
                      {
                        g0_ok = false;
                        break;
                      }
                      const u8 flags = static_cast<u8>((*w0 >> 24) & 0xFFu);
                      if ((flags & 0x80u) == 0u)
                        continue;  // disabled term
                      const u16 tgt = static_cast<u16>(*w0 & 0xFFFFu);
                      if (tgt == 124u)  // CliffCatch (e.g. Landing_Attack_Air 24 -> 124): checked
                                        // against dynamic 2.5*prefix_len+2.0u margin
                      {
                        ps.g0_has_cliff_catch = true;
                      }
                      else if (tgt == ps.status || (tgt >= 36u && tgt <= 52u) || tgt == 54u ||
                               tgt == 56u || tgt == 58u || tgt == 60u || tgt >= 274u)
                      {
                        // Active self-loop rapid move (e.g. Ness D-tilt 41->41), attack combo/DACUS
                        // (36..51), or special cancel (>=274)
                        pmask |= (PSA_READS_BTN | PSA_READS_STICK);
                      }
                    }
                  }
          if (g0_ok)
          {
            ps.psa_input_mask = pmask;
            ps.psa_ok = true;
          }
        }
      }
    }
    if (const auto wm = g.Ptr32(*mods + 0x64u))
      if (const auto lm = g.Ptr32(*wm + 0x20u))
      {
        if (const auto lb = g.Ptr32(*lm + 0x0Cu))
        {
          ps.la_basic = *lb;
          ps.hitstun = g.U32(*lb + 56u * 4u).value_or(0);
        }
        if (const auto lf = g.Ptr32(*lm + 0x14u))
          ps.la_float = *lf;
      }
    if (const auto mm = g.Ptr32(*mods + 0x08u))
    {
      if (const auto afu = g.U32(*mm + 0x40u))
        ps.anim_frame = std::bit_cast<float>(*afu);
    }
    if (const auto pm = g.Ptr32(*mods + 0x0Cu))
    {
      if (const auto fu = g.U32(*pm + 0x40u))
        ps.facing = std::bit_cast<float>(*fu);
    }
    if (const u8* sf = g.Ptr(Addr::PAD_CONFIG + 0x15Au + 6u * p + 3u, 1))
      ps.substick_smash_frames = *sf;
    if (const u8* cfg = g.Ptr(Addr::PAD_CONFIG + p * 0xCu, 12))
    {
      std::memcpy(ps.pad_cfg.data(), cfg, 12);
      ps.has_pad_cfg = true;
      // ipGcButtonConfig layout (ip_padconfig.reference.cpp):
      // 0:L(0x0040), 1:R(0x0020), 2:Z(0x0010), 3:DUP(0x0008), 4:DSIDE(0x0003), 5:DDOWN(0x0004),
      // 6:A(0x0100), 7:B(0x0200), 9:Y(0x0800), 10:X(0x0400). Actions:
      // 0=Atk,1=Spec,2=Jump,3=Guard,4=Grab,>=10=Taunt/None.
      constexpr std::pair<int, u16> map[] = {{0, 0x0040}, {1, 0x0020}, {2, 0x0010}, {3, 0x0008},
                                             {4, 0x0003}, {5, 0x0004}, {6, 0x0100}, {7, 0x0200},
                                             {9, 0x0800}, {10, 0x0400}};
      u16 m_always = 0, m_nom = 0;
      for (const auto& [idx, bit] : map)
      {
        const u8 act = cfg[idx];
        if (act == 0 || act >= 10)
        {
          m_always |= bit;
          m_nom |= bit;
        }
        else if (act == 1 || act == 2)
        {
          m_nom |= bit;
        }
        // Guard(3), Grab(4), and any unknown action(5..9) are NEVER allowed in airborne hitstun
      }
      ps.hs_mask_always = m_always;
      ps.hs_mask_nometeor = m_nom;
    }
  }
}

bool IsDeadStandbyEntry(u32 s)
{
  return s == 189 || s == 267 || s == 270;
}
bool IsDamageHitstunStatus(u32 s)
{
  return s >= 67 && s <= 72;
}
std::pair<float, float> PpcMainNormLive(s8 raw_x, s8 raw_y, const GuestLiveConsts& rc)
{
  float f0 = static_cast<float>(raw_x);
  float f1 = static_cast<float>(raw_y);
  const float r2 = static_cast<float>(static_cast<float>(f0 * f0) + static_cast<float>(f1 * f1));
  const float r2_lim = static_cast<float>(rc.main_radius * rc.main_radius);
  if (r2 > r2_lim)
  {
    const double rsq = Common::ApproximateReciprocalSquareRoot(static_cast<double>(r2));
    const float root = static_cast<float>(1.0 / rsq);
    const float scale =
        static_cast<float>(static_cast<double>(rc.main_radius) / static_cast<double>(root));
    f0 = static_cast<float>(static_cast<s32>(static_cast<float>(f0 * scale)));
    f1 = static_cast<float>(static_cast<s32>(static_cast<float>(f1 * scale)));
  }
  auto finish = [&](float v) -> float {
    float fv = static_cast<float>(v * rc.main_mult);
    if (fv > rc.main_max)
      fv = rc.main_max;
    else if (fv < rc.main_min)
      fv = rc.main_min;
    if (std::fabs(fv) <= rc.main_dead)
      fv = 0.0f;
    return fv;
  };
  return {finish(f0), finish(f1)};
}

std::pair<float, float> PpcMainNormPadLive(const u8* pad, const GuestLiveConsts& rc)
{
  return PpcMainNormLive(static_cast<s8>(pad[0x30]), static_cast<s8>(pad[0x31]), rc);
}

std::pair<float, float> PpcMainNormVBrawl(s8 raw_x, s8 raw_y, const GuestLiveConsts& rc)
{
  auto finish = [&](s8 raw) -> float {
    float fv = static_cast<float>(static_cast<float>(raw) * rc.main_mult);
    if (fv > rc.main_max)
      fv = rc.main_max;
    else if (fv < rc.main_min)
      fv = rc.main_min;
    if (std::fabs(fv) <= rc.main_dead)
      fv = 0.0f;
    return fv;
  };
  return {finish(raw_x), finish(raw_y)};
}

std::pair<float, float> PpcMainNormPadForState(const u8* pad, const OnlineFrameState& sf)
{
  if (sf.caps.main_stick == MainStickKind::StockRect)
    return PpcMainNormVBrawl(static_cast<s8>(pad[0x30]), static_cast<s8>(pad[0x31]), sf.rc);
  return PpcMainNormPadLive(pad, sf.rc);
}

bool VBrawlCStickNeutralEqual(s8 x1, s8 y1, s8 x2, s8 y2)
{
  if (x1 == x2 && y1 == y2)
    return true;
  const int r1 =
      static_cast<int>(x1) * static_cast<int>(x1) + static_cast<int>(y1) * static_cast<int>(y1);
  const int r2 =
      static_cast<int>(x2) * static_cast<int>(x2) + static_cast<int>(y2) * static_cast<int>(y2);
  // Two exact stock Brawl neutral equivalence classes: (<20 resets smashFrames) or ([20..2500]
  // leaves it unchanged)
  return (r1 < 20 && r2 < 20) || (r1 >= 20 && r1 <= 2500 && r2 >= 20 && r2 <= 2500);
}

bool TrigEqualLive(int a, int b, bool is_shield, int shield_raw)
{
  if (a == b)
    return true;
  if (!is_shield)
    return true;
  return (a < shield_raw) == (b < shield_raw);
}

bool IsUniversalPassiveLocked(u32 s)
{
  return s == 66 || s == 74 || s == 75 || (s >= 81 && s <= 83) || (s >= 86 && s <= 89) || s == 91 ||
         s == 96 || s == 97 || s == 100 || s == 116 || (s >= 118 && s <= 120);
}

bool IsNonJabGroundAtk(u32 s)
{
  return s == 44 || s == 50;
}
bool IsLandDodgeLocked(u32 s)
{
  return s == 24 || s == 34 || s == 35;
}
bool IsAtkMoreOrGrab(u32 s)
{
  return (s >= 38 && s <= 41) || s == 52 || s == 54 || s == 56 || s == 60;
}

bool NeutralCStick(s8 x1, s8 y1, s8 x2, s8 y2)
{
  if (x1 == x2 && y1 == y2)
    return true;
  const int ax1 = x1, ay1 = y1, ax2 = x2, ay2 = y2;
  if (ax1 * ax1 + ay1 * ay1 >= 2500 || ax2 * ax2 + ay2 * ay2 >= 2500)
    return false;
  if (std::abs(ax1) > 42 || std::abs(ay1) > 42 || std::abs(ax2) > 42 || std::abs(ay2) > 42)
    return false;
  const int s1 = (ay1 > 0) ? 1 : (ay1 < 0 ? -1 : 0);
  const int s2 = (ay2 > 0) ? 1 : (ay2 < 0 ? -1 : 0);
  return s1 == s2;
}

bool SamePad(const u8* x, const u8* y, const OnlineFrameState& st, u32 p)
{
  if (std::memcmp(x, y, INPUT_SIZE) == 0)
    return true;
  if (p >= 4u)
    return false;
  if (x[0x38] != 0 || y[0x38] != 0)
    return false;
  for (size_t i = 0x3c; i < 0x40; ++i)
    if (x[i] != 0 || y[i] != 0)
      return false;
  for (size_t i = 0; i < INPUT_SIZE; ++i)
  {
    if (i >= 0x30 && i <= 0x35)
      continue;
    if (x[i] != y[i])
      return false;
  }
  if (x[0x30] != y[0x30] || x[0x31] != y[0x31])
  {
    if (st.caps.main_stick == MainStickKind::Unknown || !st.rc.main_ok ||
        PpcMainNormPadForState(x, st) != PpcMainNormPadForState(y, st))
      return false;
  }
  if (x[0x32] != y[0x32] || x[0x33] != y[0x33])
  {
    if (st.caps.cstick == CStickKind::SingleZoneHook)
    {
      if (!NeutralCStick(static_cast<s8>(x[0x32]), static_cast<s8>(x[0x33]),
                         static_cast<s8>(y[0x32]), static_cast<s8>(y[0x33])))
        return false;
    }
    else if (st.caps.cstick == CStickKind::StockTwoZone)
    {
      if (!VBrawlCStickNeutralEqual(static_cast<s8>(x[0x32]), static_cast<s8>(x[0x33]),
                                    static_cast<s8>(y[0x32]), static_cast<s8>(y[0x33])))
        return false;
    }
    else
    {
      return false;
    }
  }
  if (x[0x34] != y[0x34] || x[0x35] != y[0x35])
  {
    if (st.caps.trig == TrigKind::StockUnused)
      return true;
    if (st.caps.trig != TrigKind::OpVarHook || !st.pad_cfg_ok[p] || !st.rc.hook_consts_ok)
      return false;
    for (size_t i = 0; i < 2; ++i)
      if (!TrigEqualLive(x[0x34 + i], y[0x34 + i], st.pad_cfg_lr[p][i] == Addr::PAD_ACTION_SHIELD,
                         st.rc.trig_shield_raw))
        return false;
  }
  return true;
}

struct LocalizedHistoryPatch
{
  u32 port = 0;
  bool patch_stick = false;
  float stick_x = 0.0f, stick_y = 0.0f, prev_stick_x = 0.0f, prev_stick_y = 0.0f;
  bool patch_xflick = false;
  u8 xf_hold = 0, xf_aa = 254, xf_ab = 0, xf_ae = 254, xf_af = 0, xf_b2 = 254, xf_b3 = 0;
  bool patch_yflick = false;
  u8 yf_ac = 254, yf_ad = 0, yf_b0 = 254, yf_b1 = 0, yf_b4 = 254, yf_b5 = 0;
  u8 tj_prev = 254, tj_cur = 254;
  bool patch_btn = false;
  u32 m_button = 0, m_prev_button = 0, m_trigger = 0, m_release = 0, raw_gc_btn = 0;
  std::array<u8, 34> tc{};
  float trig_l = 0.0f, prev_trig_l = 0.0f;
  bool patch_trig = false;
  u8 cur_l = 0, cur_r = 0, prev_l = 0, prev_r = 0;
  float trig_max_f = 0.0f, trig_min_f = 0.0f;
  bool patch_cstick = false;
  s8 cur_cx = 0, cur_cy = 0, prev_cx = 0, prev_cy = 0;
  float cstick_scale_f = 0.0f;
  u32 entry_addr = 0, ctrl_mod = 0, la_basic = 0, la_float = 0;
  float facing = 1.0f;
  bool patch_bonus = false;
  u8 flick_bonus = 254, flick_bonus_lr = 254;
  bool patch_ucf = false;
  u16 ucf_hold = 0;
  bool has_ucf_counter = false;
  bool has_raw_btn_la85 = false;
};

struct PatchJournalEntry
{
  s64 frame = -1;
  std::array<std::optional<LocalizedHistoryPatch>, 4> ports;
};
std::array<PatchJournalEntry, HISTORY_SIZE> patch_journal{};

bool ComputeMappedButtons(u16 raw_gc, const std::array<u8, 12>& cfg, u32* out_btn)
{
  u32 mb = (cfg[11] & 0x80u) ? 0x00008000u : 0u;
  constexpr std::pair<int, u16> map[] = {{0, 0x0040}, {1, 0x0020}, {2, 0x0010}, {3, 0x0008},
                                         {4, 0x0003}, {5, 0x0004}, {6, 0x0100}, {7, 0x0200},
                                         {9, 0x0800}, {10, 0x0400}};
  for (const auto& [idx, bit] : map)
  {
    if ((raw_gc & bit) == 0)
      continue;
    const u8 act = cfg[idx];
    if (act == 0)
      mb |= 0x0001u;
    else if (act == 1)
      mb |= 0x0002u;
    else if (act == 2)
      mb |= 0x0004u;
    else if (act == 3)
      mb |= 0x0008u;
    else if (act == 4)
      mb |= 0x0009u;
    else if (act == 10)
      mb |= 0x0400u;
    else if (act == 11)
      mb |= 0x0800u;
    else if (act == 12)
      mb |= 0x1000u;
    else if (act >= 13)
    { /* None */
    }
    else
      return false;  // unknown action 5..9: conservative bailout
  }
  // Fixed physical/directional bits observed in live P+ soController
  if (raw_gc & 0x0001u)
    mb |= 0x2040u;  // DLEFT
  if (raw_gc & 0x0002u)
    mb |= 0x40C0u;  // DRIGHT
  if (raw_gc & 0x0008u)
    mb |= 0x0080u;  // DUP
  if (raw_gc & 0x0200u)
    mb |= 0x0040u;  // B
  if (raw_gc & 0x0400u)
    mb |= 0x00C0u;  // X
  if (raw_gc & 0x0800u)
    mb |= 0x0080u;  // Y
  if ((raw_gc & 0x0300u) == 0x0300u)
    mb |= 0x0010u;  // StockShare (A + B, ip_padconfig.cpp:201)
  *out_btn = mb;
  return true;
}
void StepTriggerCountsLive(std::array<u8, 34>& tc, u32 m_trig, bool tap_jump_edge,
                           const std::array<u32, 17>& live_masks)
{
  for (int i = 0; i < 17; ++i)
  {
    const bool fire = ((m_trig & live_masks[i]) != 0) || (i == 2 && tap_jump_edge);
    if (fire)
    {
      tc[2 * i] = tc[2 * i + 1];
      tc[2 * i + 1] = 0;
    }
    else if (tc[2 * i + 1] < 254)
    {
      ++tc[2 * i + 1];
    }
  }
}

void WriteBeU32(Memory::MemoryManager& mem, u32 addr, u32 val)
{
  const u32 be = Common::swap32(val);
  mem.CopyToEmu(addr, reinterpret_cast<const u8*>(&be), 4);
}
void WriteBeF32(Memory::MemoryManager& mem, u32 addr, float val)
{
  WriteBeU32(mem, addr, std::bit_cast<u32>(val));
}

bool CanApply(const Guest& g, s64 frame, const LocalizedHistoryPatch& hp)
{
  const auto entry_opt = FindFighterEntryForPort(g, hp.port);
  if (!entry_opt)
    return false;
  const u32 entry = *entry_opt;

  const u8* act = g.Ptr(entry + 0x0Au, 1);
  if (!act)
    return false;
  const auto ftr = g.Ptr32(entry + 0x34u + 8u * (*act));
  if (!ftr)
    return false;
  const auto acc = g.Ptr32(*ftr + 0x60u);
  if (!acc)
    return false;
  const auto mods = g.Ptr32(*acc + 0xD8u);
  if (!mods)
    return false;
  const u32 live_cm = g.Ptr32(*mods + 0x5Cu).value_or(0);
  u32 live_lb = 0, live_lf = 0;
  if (const auto wm = g.Ptr32(*mods + 0x64u))
    if (const auto lm = g.Ptr32(*wm + 0x20u))
    {
      live_lb = g.Ptr32(*lm + 0x0Cu).value_or(0);
      live_lf = g.Ptr32(*lm + 0x14u).value_or(0);
    }

  const auto& captured = online_states[static_cast<size_t>(frame) % HISTORY_SIZE];
  const u8* config = g.Ptr(Addr::PAD_CONFIG + hp.port * 12, 12);
  if (captured.frame != frame || !config || !captured.ports[hp.port].has_pad_cfg ||
      std::memcmp(config, captured.ports[hp.port].pad_cfg.data(), 12))
    return false;
  if (hp.entry_addr != entry || !hp.ctrl_mod || live_cm != hp.ctrl_mod || !g.Ptr(live_cm, 0xb8))
    return false;
  if ((hp.patch_btn || hp.patch_trig) &&
      (!hp.la_basic || live_lb != hp.la_basic || !g.Ptr(live_lb, 0x158)))
    return false;
  if ((hp.patch_trig || hp.patch_cstick) &&
      (!hp.la_float || live_lf != hp.la_float || !g.Ptr(live_lf, 0xa8)))
    return false;
  if (hp.patch_trig && !(hp.trig_max_f > 0 && hp.trig_min_f > 0))
    return false;
  return !hp.patch_cstick || hp.cstick_scale_f > 0;
}

void Apply(Core::System& system, const LocalizedHistoryPatch& hp)
{
  auto& mem = system.GetMemory();
  const Guest g(mem);
  if (hp.patch_stick)
  {
    WriteBeF32(mem, hp.ctrl_mod + 0x38u, hp.stick_x);
    WriteBeF32(mem, hp.ctrl_mod + 0x3Cu, hp.stick_y);
    WriteBeF32(mem, hp.ctrl_mod + 0x40u, hp.prev_stick_x);
    WriteBeF32(mem, hp.ctrl_mod + 0x44u, hp.prev_stick_y);
  }
  if (hp.patch_xflick)
  {
    if (hp.has_ucf_counter)
      mem.CopyToEmu(hp.ctrl_mod + 0x29u, &hp.xf_hold, 1);
    mem.CopyToEmu(hp.ctrl_mod + 0xAAu, &hp.xf_aa, 1);
    mem.CopyToEmu(hp.ctrl_mod + 0xABu, &hp.xf_ab, 1);
    mem.CopyToEmu(hp.ctrl_mod + 0xAEu, &hp.xf_ae, 1);
    mem.CopyToEmu(hp.ctrl_mod + 0xAFu, &hp.xf_af, 1);
    mem.CopyToEmu(hp.ctrl_mod + 0xB2u, &hp.xf_b2, 1);
    mem.CopyToEmu(hp.ctrl_mod + 0xB3u, &hp.xf_b3, 1);
  }
  if (hp.patch_yflick)
  {
    mem.CopyToEmu(hp.ctrl_mod + 0xACu, &hp.yf_ac, 1);
    mem.CopyToEmu(hp.ctrl_mod + 0xADu, &hp.yf_ad, 1);
    mem.CopyToEmu(hp.ctrl_mod + 0xB0u, &hp.yf_b0, 1);
    mem.CopyToEmu(hp.ctrl_mod + 0xB1u, &hp.yf_b1, 1);
    mem.CopyToEmu(hp.ctrl_mod + 0xB4u, &hp.yf_b4, 1);
    mem.CopyToEmu(hp.ctrl_mod + 0xB5u, &hp.yf_b5, 1);
    if (!hp.patch_btn)
    {
      mem.CopyToEmu(hp.ctrl_mod + 0x8Cu, &hp.tj_prev, 1);
      mem.CopyToEmu(hp.ctrl_mod + 0x8Du, &hp.tj_cur, 1);
    }
  }
  if (hp.patch_btn)
  {
    WriteBeF32(mem, hp.ctrl_mod + 0x68u, hp.trig_l);
    WriteBeF32(mem, hp.ctrl_mod + 0x6Cu, hp.prev_trig_l);
    WriteBeU32(mem, hp.ctrl_mod + 0x74u, hp.m_button);
    WriteBeU32(mem, hp.ctrl_mod + 0x78u, hp.m_prev_button);
    WriteBeU32(mem, hp.ctrl_mod + 0x80u, hp.m_trigger);
    WriteBeU32(mem, hp.ctrl_mod + 0x84u, hp.m_release);
    mem.CopyToEmu(hp.ctrl_mod + 0x88u, hp.tc.data(), 34);
    if (hp.has_raw_btn_la85)
      WriteBeU32(mem, hp.la_basic + 0x154u, hp.raw_gc_btn);
  }
  if (hp.patch_trig)
  {
    const u8* cfg = g.Ptr(Addr::PAD_CONFIG + hp.port * 0xCu, 2);
    const bool l_sh = cfg && cfg[0] == Addr::PAD_ACTION_SHIELD;
    const bool r_sh = cfg && cfg[1] == Addr::PAD_ACTION_SHIELD;
    auto trig_ratio = [&](int raw) -> float {
      const float clamped = std::min(static_cast<float>(raw), hp.trig_max_f);
      return static_cast<float>(static_cast<double>(clamped) / static_cast<double>(hp.trig_max_f));
    };
    const float cl = l_sh ? trig_ratio(hp.cur_l) : 0.0f;
    const float cr = r_sh ? trig_ratio(hp.cur_r) : 0.0f;
    const float pl = l_sh ? trig_ratio(hp.prev_l) : 0.0f;
    const float pr = r_sh ? trig_ratio(hp.prev_r) : 0.0f;
    WriteBeF32(mem, hp.la_float + 0x90u, cl);
    WriteBeF32(mem, hp.la_float + 0x94u, cr);
    WriteBeF32(mem, hp.la_float + 0xA0u, pl);
    WriteBeF32(mem, hp.la_float + 0xA4u, pr);
    u32 lb77 = 0;
    if (cl >= hp.trig_min_f || cr >= hp.trig_min_f)
      lb77 = ((cl >= hp.trig_min_f && pl < hp.trig_min_f) ||
              (cr >= hp.trig_min_f && pr < hp.trig_min_f)) ?
                 1u :
                 2u;
    WriteBeU32(mem, hp.la_basic + 0x134u, lb77);
  }
  if (hp.patch_cstick)
  {
    auto cscale = [&](s8 v, float fac) {
      return std::clamp(static_cast<float>(v) * hp.cstick_scale_f * fac, -1.0f, 1.0f);
    };
    WriteBeF32(mem, hp.la_float + 0x88u, cscale(hp.cur_cx, hp.facing));
    WriteBeF32(mem, hp.la_float + 0x8Cu, cscale(hp.cur_cy, 1.0f));
    WriteBeF32(mem, hp.la_float + 0x98u, cscale(hp.prev_cx, hp.facing));
    WriteBeF32(mem, hp.la_float + 0x9Cu, cscale(hp.prev_cy, 1.0f));
  }
  if (hp.patch_bonus)
  {
    mem.CopyToEmu(hp.ctrl_mod + 0xB6u, &hp.flick_bonus, 1);
    mem.CopyToEmu(hp.ctrl_mod + 0xB7u, &hp.flick_bonus_lr, 1);
  }
  if (hp.patch_ucf && hp.has_ucf_counter)
  {
    const u8 ucf_be[2] = {static_cast<u8>(hp.ucf_hold >> 8), static_cast<u8>(hp.ucf_hold & 0xFFu)};
    mem.CopyToEmu(hp.ctrl_mod + 0x28u, ucf_be, 2);
  }
}

void Remember(s64 gf, const LocalizedHistoryPatch& hp)
{
  auto& slot = patch_journal[static_cast<size_t>(gf) % HISTORY_SIZE];
  if (slot.frame != gf)
  {
    slot = {};
    slot.frame = gf;
  }
  slot.ports[hp.port] = hp;
  auto& os = online_states[static_cast<size_t>(gf) % HISTORY_SIZE];
  if (os.frame == gf)
  {
    auto& ps = os.ports[hp.port];
    if (hp.patch_stick)
    {
      ps.stick_x = hp.stick_x;
      ps.stick_y = hp.stick_y;
    }
    if (hp.patch_xflick)
    {
      ps.xf_hold = hp.xf_hold;
      ps.xf_aa = hp.xf_aa;
      ps.xf_ab = hp.xf_ab;
      ps.xf_ae = hp.xf_ae;
      ps.xf_af = hp.xf_af;
      ps.xf_b2 = hp.xf_b2;
      ps.xf_b3 = hp.xf_b3;
    }
    if (hp.patch_yflick)
    {
      ps.yf_ac = hp.yf_ac;
      ps.yf_ad = hp.yf_ad;
      ps.yf_b0 = hp.yf_b0;
      ps.yf_b1 = hp.yf_b1;
      ps.yf_b4 = hp.yf_b4;
      ps.yf_b5 = hp.yf_b5;
      if (!hp.patch_btn)
      {
        ps.tc[4] = hp.tj_prev;
        ps.tc[5] = hp.tj_cur;
      }
    }
    if (hp.patch_btn)
    {
      ps.m_button = hp.m_button;
      ps.tc = hp.tc;
    }
    if (hp.patch_bonus)
    {
      ps.flick_bonus = hp.flick_bonus;
      ps.flick_bonus_lr = hp.flick_bonus_lr;
    }
    if (hp.patch_ucf)
    {
      ps.ucf_hold = hp.ucf_hold;
      ps.xf_hold = static_cast<u8>(hp.ucf_hold & 0xFFu);
    }
  }
}
}  // namespace

void Reset()
{
  online_states.fill({});
  patch_journal.fill({});
  psa_scan_cache.fill({});
}

void Capture(Core::System& system, s64 frame)
{
  auto& slot = patch_journal[static_cast<size_t>(frame) % HISTORY_SIZE];
  slot = {};
  ReadFrame(system, frame);
}

bool Restore(Core::System& system, s64 frame)
{
  const auto& slot = patch_journal[static_cast<size_t>(frame) % HISTORY_SIZE];
  if (slot.frame == frame)
  {
    const Guest g(system.GetMemory());
    for (const auto& patch : slot.ports)
      if (patch && !CanApply(g, frame, *patch))
        return false;
    for (const auto& patch : slot.ports)
      if (patch)
        Apply(system, *patch);
  }
  for (auto& entry : patch_journal)
    if (entry.frame > frame)
      entry = {};
  for (auto& entry : online_states)
    if (entry.frame > frame)
      entry.frame = -1;
  return true;
}

bool TryCorrect(Core::System& system, s64 f0, const PadSlots& previous,
                std::span<const Correction> ctx)
{
  if (f0 <= 0 || ctx.empty() || ctx.size() >= HISTORY_SIZE)
    return false;
  const int prefix_len = static_cast<int>(ctx.size());
  const s64 f_last = f0 + prefix_len - 1;
  u32 changed_ports = 0;
  for (const auto& pair : ctx)
  {
    if (!pair.predicted)
      return false;
    for (u32 p = 0; p < 4; ++p)
    {
      const size_t offset = p * INPUT_SIZE;
      if (std::memcmp(pair.predicted->data() + offset, pair.actual.data() + offset, INPUT_SIZE))
        changed_ports |= 1u << p;
    }
  }
  const auto& st_now = online_states[static_cast<size_t>(f_last) % HISTORY_SIZE];
  if (st_now.frame != f_last)
    return false;

  std::vector<std::pair<s64, LocalizedHistoryPatch>> local_patches;
  for (u32 p = 0; p < 4u; ++p)
  {
    if ((changed_ports & (1u << p)) == 0)
      continue;

    // A second port may differ only in analog inputs, including on stock Brawl.
    bool same_pad = true;
    for (int i = 0; i < prefix_len; ++i)
    {
      const s64 gf = f0 + i;
      const auto& st_f = online_states[static_cast<size_t>(gf) % HISTORY_SIZE];
      const u8* x = ctx[i].predicted->data() + p * INPUT_SIZE;
      const u8* y = ctx[i].actual.data() + p * INPUT_SIZE;
      if (st_f.frame != gf || !SamePad(x, y, st_f, p))
      {
        same_pad = false;
        break;
      }
    }
    if (same_pad)
      continue;

    // With the single-zone hook, also check the full neutral circle.

    {
      bool ok_cs = true;
      for (int i = 0; i < prefix_len; ++i)
      {
        const s64 gf = f0 + i;
        const auto& sf = online_states[static_cast<size_t>(gf) % HISTORY_SIZE];
        const u8* x = ctx[i].predicted->data() + p * INPUT_SIZE;
        const u8* y = ctx[i].actual.data() + p * INPUT_SIZE;
        if (sf.frame != gf || sf.caps.main_stick != MainStickKind::CircularHook ||
            sf.caps.trig != TrigKind::OpVarHook || sf.caps.cstick != CStickKind::SingleZoneHook ||
            !sf.rc.main_ok || !sf.rc.cstick_ok || !sf.rc.hook_consts_ok)
        {
          ok_cs = false;
          break;
        }
        if (x[0x38] != 0 || y[0x38] != 0)
        {
          ok_cs = false;
          break;
        }
        for (size_t k = 0x3c; k < 0x40; ++k)
          if (x[k] != 0 || y[k] != 0)
          {
            ok_cs = false;
            break;
          }
        for (size_t k = 0; k < INPUT_SIZE; ++k)
        {
          if (k >= 0x30 && k <= 0x35)
            continue;
          if (x[k] != y[k])
          {
            ok_cs = false;
            break;
          }
        }
        if (!ok_cs)
          break;
        if ((x[0x30] != y[0x30] || x[0x31] != y[0x31]) &&
            PpcMainNormPadLive(x, sf.rc) != PpcMainNormPadLive(y, sf.rc))
        {
          ok_cs = false;
          break;
        }
        if (x[0x34] != y[0x34] || x[0x35] != y[0x35])
        {
          if (!sf.pad_cfg_ok[p] ||
              !TrigEqualLive(x[0x34], y[0x34], sf.pad_cfg_lr[p][0] == 3u, sf.rc.trig_shield_raw) ||
              !TrigEqualLive(x[0x35], y[0x35], sf.pad_cfg_lr[p][1] == 3u, sf.rc.trig_shield_raw))
          {
            ok_cs = false;
            break;
          }
        }
        if (x[0x32] != y[0x32] || x[0x33] != y[0x33])
        {
          const int r1 = static_cast<s8>(x[0x32]) * static_cast<s8>(x[0x32]) +
                         static_cast<s8>(x[0x33]) * static_cast<s8>(x[0x33]);
          const int r2 = static_cast<s8>(y[0x32]) * static_cast<s8>(y[0x32]) +
                         static_cast<s8>(y[0x33]) * static_cast<s8>(y[0x33]);
          if (r1 >= sf.rc.cstick_r2 || r2 >= sf.rc.cstick_r2)
          {
            ok_cs = false;
            break;
          }
        }
      }
      if (ok_cs)
      {
        continue;
      }
    }
    // Check the frame before the correction and every frame it would replace.
    const auto& st_prev = online_states[static_cast<size_t>(f0 - 1) % HISTORY_SIZE];
    if (st_prev.frame != f0 - 1)
      return false;
    const u32 st0 = st_prev.ports[p].status;
    const u32 sit0 = st_prev.ports[p].situation;
    const u32 entry0 = st_prev.ports[p].entry_addr;
    if (entry0 == 0 || st0 == UINT32_MAX)
      return false;
    const GuestControllerCaps caps0 = st_prev.caps;
    auto sf_rc_ok = [&](const OnlineFrameState& sfi) -> bool {
      if (!sfi.caps.AllKnown() || !(sfi.caps == caps0))
        return false;
      if (!(sfi.rc.main_ok && sfi.rc.flick_ok && sfi.rc.param_ok && sfi.rc.cstick_ok &&
            sfi.rc.btn_masks_ok))
        return false;
      if (sfi.caps.trig == TrigKind::OpVarHook && !sfi.rc.hook_consts_ok)
        return false;
      return true;
    };
    bool all_rc_ok = sf_rc_ok(st_prev);
    bool same_status = true;
    bool same_sit = (sit0 != UINT32_MAX);
    bool single_inst = (st_prev.ports[p].instance_count == 1);
    bool all_on = (st_prev.ports[p].ctrl_is_off == 0);
    bool zero_hitlag = (st_prev.ports[p].hitlag == 0);
    bool zero_iasa = (st_prev.ports[p].iasa_groups_mask == 0);
    bool all_no_clatter = (st_prev.ports[p].clatter_ok && !st_prev.ports[p].clatter_active &&
                           st_prev.ports[p].link_ctrl_ok && !st_prev.ports[p].link_ctrl_active);
    bool all_no_articles = (st_prev.ports[p].articles_ok && st_prev.ports[p].articles_count == 0);
    bool all_hs2 = IsDamageHitstunStatus(st0) && (st_prev.ports[p].hitstun >= 2);
    const float edge_margin =
        2.5f * static_cast<float>(prefix_len) + 2.0f;  // 4.5u @1f, 7.0u @2f, 9.5u @3f
    auto g_reads_sx = [&](const OnlinePortState& ps) -> bool {
      if (!ps.ground_ok || ps.ground_correct_kind == 3u || ps.ground_cliff_check == 1u ||
          ps.ground_cliff_check == 3u)
        return true;
      if (ps.g0_has_cliff_catch && (ps.floor_cliff_flag || ps.floor_edge_dist <= edge_margin))
        return true;
      return false;
    };
    bool any_ground_sx = g_reads_sx(st_prev.ports[p]);
    bool any_kin_stick = !st_prev.ports[p].kinetic_ok || st_prev.ports[p].kin_reads_stick;
    u8 any_psa_mask = st_prev.ports[p].psa_ok ?
                          st_prev.ports[p].psa_input_mask :
                          static_cast<u8>(PSA_READS_BTN | PSA_READS_STICK | PSA_READS_CS);
    float prev_af = st_prev.ports[p].anim_frame;

    for (int i = 0; i < prefix_len; ++i)
    {
      const s64 gf = f0 + i;
      const auto& sf = online_states[static_cast<size_t>(gf) % HISTORY_SIZE];
      if (sf.frame != gf)
        return false;
      if (!sf_rc_ok(sf))
        all_rc_ok = false;
      const auto& ps = sf.ports[p];
      if (ps.entry_addr != entry0 || ps.ctrl_mod != st_prev.ports[p].ctrl_mod ||
          !std::isfinite(ps.anim_frame) || !std::isfinite(prev_af) || !ps.has_pad_cfg ||
          !st_prev.ports[p].has_pad_cfg || ps.pad_cfg != st_prev.ports[p].pad_cfg)
        return false;
      if (ps.status != st0 || ps.anim_frame < prev_af || (ps.anim_frame < 0.5f && prev_af >= 0.5f))
        same_status = false;
      prev_af = ps.anim_frame;
      if (ps.situation != sit0)
        same_sit = false;
      if (ps.instance_count != 1)
        single_inst = false;
      if (ps.ctrl_is_off != 0)
        all_on = false;
      if (ps.hitlag != 0)
        zero_hitlag = false;
      if (ps.iasa_groups_mask != 0)
        zero_iasa = false;
      if (!ps.clatter_ok || ps.clatter_active || !ps.link_ctrl_ok || ps.link_ctrl_active)
        all_no_clatter = false;
      if (!ps.articles_ok || ps.articles_count != 0)
        all_no_articles = false;
      if (!IsDamageHitstunStatus(ps.status) || ps.hitstun < 2)
        all_hs2 = false;
      if (g_reads_sx(ps))
        any_ground_sx = true;
      if (!ps.kinetic_ok || ps.kin_reads_stick)
        any_kin_stick = true;
      any_psa_mask |= (ps.psa_ok ? ps.psa_input_mask :
                                   static_cast<u8>(PSA_READS_BTN | PSA_READS_STICK | PSA_READS_CS));
    }
    if (!all_rc_ok)
    {
      return false;
    }
    if (!single_inst || !all_on)
      return false;

    const u8* prev0_pad = previous.data() + p * INPUT_SIZE;
    // Simulate soControllerImpl::update for this port. Each attempt starts from the
    // previous capture. Only keep the writes from a rule that accepts the entire burst.
    const auto port_start = local_patches.size();
    auto try_correction = [&](auto&& frame_predicate, bool allow_btn_patch, bool allow_trig_patch,
                              bool allow_cs_patch, bool enforce_engine_guards) -> bool {
      local_patches.resize(port_start);
      bool need_stick = false, need_xflick = false, need_yflick = false;
      bool need_btn = false, need_trig = false, need_cs = false;
      for (int i = 0; i < prefix_len; ++i)
      {
        const s64 gf = f0 + i;
        const auto& sf = online_states[static_cast<size_t>(gf) % HISTORY_SIZE];
        if (!sf.caps.AllKnown() || !(sf.caps == caps0))
          return false;
        const u8* x = ctx[i].predicted->data() + p * INPUT_SIZE;
        const u8* y = ctx[i].actual.data() + p * INPUT_SIZE;
        if (x[0x38] != 0 || y[0x38] != 0)
          return false;
        for (size_t k = 0x3c; k < 0x40; ++k)
          if (x[k] != 0 || y[k] != 0)
            return false;
        for (size_t k = 8; k < INPUT_SIZE; ++k)
        {
          if (k >= 0x30 && k <= 0x35)
            continue;
          if (x[k] != y[k])
            return false;
        }
        // The game repeats the GameCube buttons at +6. Only tolerate differences there
        // when both pads contain an exact copy of their respective physical buttons.
        if ((x[6] != y[6] || x[7] != y[7]) &&
            (x[6] != x[2] || x[7] != x[3] || y[6] != y[2] || y[7] != y[3]))
          return false;
        if (x[0] != y[0] || x[1] != y[1] || x[4] != y[4] || x[5] != y[5])
          return false;
        const u16 bx = (static_cast<u16>(x[2]) << 8) | x[3];
        const u16 by = (static_cast<u16>(y[2]) << 8) | y[3];
        if (bx != by)
        {
          if (!allow_btn_patch)
            return false;
          need_btn = true;
        }
        auto fx = PpcMainNormPadForState(x, sf), fy = PpcMainNormPadForState(y, sf);
        if (fx != fy)
        {
          need_stick = true;
          if (fx.first != fy.first)
            need_xflick = true;
          if (fx.second != fy.second)
            need_yflick = true;
        }
        if (x[0x34] != y[0x34] || x[0x35] != y[0x35])
        {
          if (sf.caps.trig == TrigKind::OpVarHook)
          {
            const bool sh_l = sf.pad_cfg_ok[p] && sf.pad_cfg_lr[p][0] == 3u;
            const bool sh_r = sf.pad_cfg_ok[p] && sf.pad_cfg_lr[p][1] == 3u;
            const bool t_eq = sf.pad_cfg_ok[p] &&
                              TrigEqualLive(x[0x34], y[0x34], sh_l, sf.rc.trig_shield_raw) &&
                              TrigEqualLive(x[0x35], y[0x35], sh_r, sf.rc.trig_shield_raw);
            if (!t_eq)
            {
              if (!allow_trig_patch)
                return false;
              need_trig = true;
            }
            else if (allow_trig_patch && sf.rc.trig_max_f > 0.0f)
            {
              const int tmax = static_cast<int>(sf.rc.trig_max_f);
              if ((sh_l && std::min<int>(x[0x34], tmax) != std::min<int>(y[0x34], tmax)) ||
                  (sh_r && std::min<int>(x[0x35], tmax) != std::min<int>(y[0x35], tmax)))
                need_trig = true;
            }
          }
        }
        if (x[0x32] != y[0x32] || x[0x33] != y[0x33])
        {
          if (sf.caps.cstick == CStickKind::StockTwoZone)
          {
            const bool cs_eq =
                VBrawlCStickNeutralEqual(static_cast<s8>(x[0x32]), static_cast<s8>(x[0x33]),
                                         static_cast<s8>(y[0x32]), static_cast<s8>(y[0x33]));
            if (!cs_eq)
            {
              if (!allow_cs_patch)
                return false;
            }
          }
          else
          {
            const int r1 = static_cast<s8>(x[0x32]) * static_cast<s8>(x[0x32]) +
                           static_cast<s8>(x[0x33]) * static_cast<s8>(x[0x33]);
            const int r2 = static_cast<s8>(y[0x32]) * static_cast<s8>(y[0x32]) +
                           static_cast<s8>(y[0x33]) * static_cast<s8>(y[0x33]);

            const bool cs_eq = r1 < sf.rc.cstick_r2 && r2 < sf.rc.cstick_r2;
            if (!cs_eq)
            {
              if (!allow_cs_patch)
                return false;
              need_cs = true;
            }
          }
        }
        if (enforce_engine_guards)
        {
          if (any_ground_sx && fx.first != fy.first)
          {
            return false;
          }
          if (any_kin_stick && fx != fy)
          {
            return false;
          }
          if ((any_psa_mask & PSA_READS_BTN) && (bx != by || need_trig))
          {
            return false;
          }
          if ((any_psa_mask & PSA_READS_STICK) && fx != fy)
          {
            return false;
          }
          if ((any_psa_mask & PSA_READS_CS) && need_cs)
          {
            return false;
          }
        }
        if (!frame_predicate(i, sf, x, y, fx, fy, bx, by))
          return false;
      }
      // Exact P+ gecko_80554E20 (NETBOOST.GCT @0x04E00, UCF/Dashback) global-write agreement guard:
      // Reject skip if predicted vs real stick disagree on firing 0x80FB0804 / 0x80FB0A44 on any
      // corrected frame
      auto step_ucf = [](u16& hh, float sx, float psx, float sy) -> bool {
        if (sx == 0.0f)
          hh = 0u;
        else
        {
          if (((std::bit_cast<u32>(sx) ^ std::bit_cast<u32>(psx)) & 0x80000000u) != 0u)
            hh = 0u;
          hh = static_cast<u16>(hh + 1u);
        }
        if (hh < 4u)
          return false;
        const float ax = std::fabs(sx) + 0.125f;
        const float ay = std::fabs(sy) + 0.125f;
        return (ax * ax + ay * ay) >= 1.0f;
      };
      if (need_stick)
      {
        // Check that cm.m_mainStick was not overridden by C-stick Smash macro,
        // PSA setMainStick, or any mod hook on any corrected frame.
        for (int i = 0; i < prefix_len; ++i)
        {
          const auto& sf = online_states[static_cast<size_t>(f0 + i) % HISTORY_SIZE];
          auto fx = PpcMainNormPadForState(ctx[i].predicted->data() + p * INPUT_SIZE, sf);
          if (sf.ports[p].raw_cap_stick_x != fx.first || sf.ports[p].raw_cap_stick_y != fx.second)
            return false;
        }
      }
      if (need_btn)
      {
        if (!st_prev.ports[p].has_pad_cfg)
          return false;
        const u16 raw_p0 = (static_cast<u16>(prev0_pad[2]) << 8) | prev0_pad[3];
        u32 calc_p0 = 0;
        if (!ComputeMappedButtons(raw_p0, st_prev.ports[p].pad_cfg, &calc_p0) ||
            calc_p0 != st_prev.ports[p].m_button)
          return false;
        for (int i = 0; i < prefix_len; ++i)
        {
          const auto& sf = online_states[static_cast<size_t>(f0 + i) % HISTORY_SIZE];
          const u8* xc = ctx[i].predicted->data() + p * INPUT_SIZE;
          const u8* yc = ctx[i].actual.data() + p * INPUT_SIZE;
          u32 mb_x = 0, mb_y = 0;
          if (!ComputeMappedButtons((static_cast<u16>(xc[2]) << 8) | xc[3],
                                    st_prev.ports[p].pad_cfg, &mb_x))
            return false;
          if (!ComputeMappedButtons((static_cast<u16>(yc[2]) << 8) | yc[3],
                                    st_prev.ports[p].pad_cfg, &mb_y))
            return false;
          // Check that cm.m_button was not overridden (e.g. C-stick Smash macro)
          if (sf.ports[p].raw_cap_m_button != mb_x)
            return false;
          // Block AppealHi/Side/Lw (0x1C00: LA-Basic[82] & taunt SFX RNG) & StockShare (0x0010:
          // Doubles A+B)
          if (((mb_x ^ mb_y) & 0x1C10u) != 0u)
            return false;
        }
      }
      u32 mb_prev = st_prev.ports[p].m_button;
      float prev_sx = st_prev.ports[p].stick_x;
      float prev_sy = st_prev.ports[p].stick_y;
      u16 ucf_h = st_prev.ports[p].ucf_hold;
      u8 h = st_prev.ports[p].xf_hold, aa = st_prev.ports[p].xf_aa, ab = st_prev.ports[p].xf_ab;
      u8 ae = st_prev.ports[p].xf_ae, af = st_prev.ports[p].xf_af, b2 = st_prev.ports[p].xf_b2,
         b3 = st_prev.ports[p].xf_b3;
      u8 ac = st_prev.ports[p].yf_ac, ad = st_prev.ports[p].yf_ad, b0 = st_prev.ports[p].yf_b0;
      u8 b1 = st_prev.ports[p].yf_b1, b4 = st_prev.ports[p].yf_b4, b5 = st_prev.ports[p].yf_b5;
      u8 fb = st_prev.ports[p].flick_bonus, fblr = st_prev.ports[p].flick_bonus_lr;
      std::array<u8, 34> tc = st_prev.ports[p].tc;
      for (int i = 0; i < prefix_len; ++i)
      {
        const s64 gf = f0 + i;
        const auto& sf = online_states[static_cast<size_t>(gf) % HISTORY_SIZE];
        const u8* y_cur = ctx[i].actual.data() + p * INPUT_SIZE;
        const u8* y_prev = (i > 0) ? (ctx[i - 1].actual.data() + p * INPUT_SIZE) : prev0_pad;
        auto fc = PpcMainNormPadForState(y_cur, sf);
        const float psx = prev_sx;
        const float psy = prev_sy;
        const bool tj_edge = (fc.second >= sf.rc.tap_jump_y && psy < sf.rc.tap_jump_y);
        LocalizedHistoryPatch hp{};
        hp.port = p;
        hp.entry_addr = sf.ports[p].entry_addr;
        hp.ctrl_mod = sf.ports[p].ctrl_mod;
        hp.la_basic = sf.ports[p].la_basic;
        hp.la_float = sf.ports[p].la_float;
        hp.facing = sf.ports[p].facing;
        hp.has_ucf_counter = (caps0.ucf == UcfKind::Counter16Hook);
        hp.has_raw_btn_la85 = (caps0.button == ButtonKind::RawNewPhysHook);
        if (need_stick)
        {
          hp.patch_stick = true;
          hp.stick_x = fc.first;
          hp.stick_y = fc.second;
          hp.prev_stick_x = psx;
          hp.prev_stick_y = psy;
          const float m_now = std::sqrt(fc.first * fc.first + fc.second * fc.second);
          const float m_prv = std::sqrt(psx * psx + psy * psy);
          const float thr = std::sqrt(sf.rc.flick_bonus_sq);
          if (m_now >= thr)
          {
            if (m_prv >= thr)
            {
              if (fb < 254)
                ++fb;
            }
            else
              fb = 0;
          }
          else
            fb = 254;
          hp.patch_bonus = true;
          hp.flick_bonus = fb;
          hp.flick_bonus_lr = fblr;
          if (caps0.ucf == UcfKind::Counter16Hook)
          {
            step_ucf(ucf_h, fc.first, psx, fc.second);
            hp.patch_ucf = true;
            hp.ucf_hold = ucf_h;
            h = static_cast<u8>(ucf_h & 0xFFu);
          }
        }
        if (need_xflick)
        {
          if (b2 < 254)
            ++b2;
          if (fc.first >= sf.rc.flick_pos)
          {
            if (psx >= sf.rc.flick_pos)
            {
              if (h < 254)
                ++h;
              if (aa < 254)
                ++aa;
              if (ae < 254)
                ++ae;
            }
            else
            {
              h = 1;
              b2 = 0;
              ae = 0;
              aa = 0;
              b3 = 1;
              af = 1;
              ab = 1;
            }
          }
          else if (fc.first <= sf.rc.flick_neg)
          {
            if (psx <= sf.rc.flick_neg)
            {
              if (h < 254)
                ++h;
              if (aa < 254)
                ++aa;
              if (ae < 254)
                ++ae;
            }
            else
            {
              h = 1;
              b2 = 0;
              ae = 0;
              aa = 0;
              b3 = 255;
              af = 255;
              ab = 255;
            }
          }
          else
          {
            h = 0;
            aa = 254;
            ab = 0;
            ae = 254;
          }
          hp.patch_xflick = true;
          hp.xf_hold = static_cast<u8>(ucf_h & 0xFFu);
          hp.xf_aa = aa;
          hp.xf_ab = ab;
          hp.xf_ae = ae;
          hp.xf_af = af;
          hp.xf_b2 = b2;
          hp.xf_b3 = b3;
        }
        if (need_yflick)
        {
          if (b4 < 254)
            ++b4;
          if (fc.second >= sf.rc.flick_pos)
          {
            if (psy >= sf.rc.flick_pos)
            {
              if (ac < 254)
                ++ac;
              if (b0 < 254)
                ++b0;
            }
            else
            {
              b4 = 0;
              b0 = 0;
              ac = 0;
              b5 = 1;
              b1 = 1;
              ad = 1;
            }
          }
          else if (fc.second <= sf.rc.flick_neg)
          {
            if (psy <= sf.rc.flick_neg)
            {
              if (ac < 254)
                ++ac;
              if (b0 < 254)
                ++b0;
            }
            else
            {
              b4 = 0;
              b0 = 0;
              ac = 0;
              b5 = 255;
              b1 = 255;
              ad = 255;
            }
          }
          else
          {
            ac = 254;
            ad = 0;
            b0 = 254;
          }
          hp.patch_yflick = true;
          hp.yf_ac = ac;
          hp.yf_ad = ad;
          hp.yf_b0 = b0;
          hp.yf_b1 = b1;
          hp.yf_b4 = b4;
          hp.yf_b5 = b5;
          if (!need_btn)
          {
            const u16 raw_c = (static_cast<u16>(y_cur[2]) << 8) | y_cur[3];
            const u16 raw_p = (static_cast<u16>(y_prev[2]) << 8) | y_prev[3];
            const u16 raw_new_p = static_cast<u16>(raw_c & static_cast<u16>(~raw_p));
            u32 mb_new_p = 0;
            const bool j_edge =
                st_prev.ports[p].has_pad_cfg && raw_new_p != 0u &&
                ComputeMappedButtons(raw_new_p, st_prev.ports[p].pad_cfg, &mb_new_p) &&
                (((mb_new_p & ~0x8000u) & sf.rc.btn_masks[2]) != 0);
            if (tj_edge || j_edge)
            {
              tc[4] = tc[5];
              tc[5] = 0;
            }
            else if (tc[5] < 254)
            {
              ++tc[5];
            }
            hp.tj_prev = tc[4];
            hp.tj_cur = tc[5];
          }
        }
        if (need_btn)
        {
          const u16 raw_c = (static_cast<u16>(y_cur[2]) << 8) | y_cur[3];
          const u16 raw_p = (static_cast<u16>(y_prev[2]) << 8) | y_prev[3];
          u32 mb_c = 0, mb_new_phys = 0;
          ComputeMappedButtons(raw_c, st_prev.ports[p].pad_cfg, &mb_c);
          // Exact P+ 0x80764F14 / gecko_80575840 (360B, crc32=0x6DDD2A88, +08C..+0D0):
          // raw_new_phys = raw_c & ~raw_p -> setupPadStatus -> andc r10, r10, 0x8000 (clear
          // FlickJump) -> m_button.m_prev = mb_prev & ~mb_new_phys
          u32 mb_prev_eff = mb_prev;
          if (caps0.button == ButtonKind::RawNewPhysHook)
          {
            const u16 raw_new_phys = static_cast<u16>(raw_c & static_cast<u16>(~raw_p));
            if (raw_new_phys != 0u)
            {
              ComputeMappedButtons(raw_new_phys, st_prev.ports[p].pad_cfg, &mb_new_phys);
              mb_new_phys &= ~0x8000u;
            }
            mb_prev_eff = mb_prev & ~mb_new_phys;
          }
          const u32 m_tr = mb_c & ~mb_prev_eff;
          const u32 m_rl = ~mb_c & mb_prev_eff;
          StepTriggerCountsLive(tc, m_tr, tj_edge, sf.rc.btn_masks);
          const float lr_c = (mb_c & sf.rc.btn_masks[3]) ? 1.0f : 0.0f;
          const float lr_p = (mb_prev & sf.rc.btn_masks[3]) ? 1.0f : 0.0f;
          if (lr_c >= sf.rc.flick_pos)
          {
            if (lr_p >= sf.rc.flick_pos)
            {
              if (fblr < 254)
                ++fblr;
            }
            else
              fblr = 0;
          }
          else
            fblr = 254;
          hp.patch_btn = true;
          hp.m_button = mb_c;
          hp.m_prev_button = mb_prev_eff;
          hp.m_trigger = m_tr;
          hp.m_release = m_rl;
          hp.raw_gc_btn = raw_c;
          hp.tc = tc;
          hp.trig_l = lr_c;
          hp.prev_trig_l = lr_p;
          hp.patch_bonus = true;
          hp.flick_bonus = fb;
          hp.flick_bonus_lr = fblr;
          mb_prev = mb_c;
        }
        if (need_trig)
        {
          hp.patch_trig = true;
          hp.cur_l = y_cur[0x34];
          hp.cur_r = y_cur[0x35];
          hp.prev_l = y_prev[0x34];
          hp.prev_r = y_prev[0x35];
          hp.trig_max_f = sf.rc.trig_max_f;
          hp.trig_min_f = sf.rc.trig_min_f;
        }
        if (need_cs)
        {
          hp.patch_cstick = true;
          hp.cur_cx = static_cast<s8>(y_cur[0x32]);
          hp.cur_cy = static_cast<s8>(y_cur[0x33]);
          hp.prev_cx = static_cast<s8>(y_prev[0x32]);
          hp.prev_cy = static_cast<s8>(y_prev[0x33]);
          hp.cstick_scale_f = sf.rc.cstick_scale_f;
        }
        prev_sx = fc.first;
        prev_sy = fc.second;
        if (hp.patch_stick || hp.patch_xflick || hp.patch_yflick || hp.patch_btn || hp.patch_trig ||
            hp.patch_cstick || hp.patch_bonus || hp.patch_ucf)
          local_patches.emplace_back(gf, hp);
      }
      return true;
    };

    // A held smash C-stick must stay outside the active threshold on every frame.
    if (zero_hitlag && same_status && all_no_clatter && all_no_articles && st_now.caps.buf_safe &&
        !(any_psa_mask & PSA_READS_CS) && st_prev.ports[p].substick_smash_frames >= 2 &&
        st_now.pad_cfg_ok[p] && st_now.pad_cfg_cstick[p] == 5u && !(st0 >= 26 && st0 <= 28) &&
        !(st0 >= 52 && st0 <= 60) && !(st0 >= 67 && st0 <= 72) && st0 != 10)
    {
      if (try_correction(
              [&](int, const OnlineFrameState& sf, const u8* x, const u8* y,
                  std::pair<float, float> fx, std::pair<float, float> fy, u16, u16) {
                if (fx != fy)
                  return false;
                const int r1 = static_cast<s8>(x[0x32]) * static_cast<s8>(x[0x32]) +
                               static_cast<s8>(x[0x33]) * static_cast<s8>(x[0x33]);
                const int r2 = static_cast<s8>(y[0x32]) * static_cast<s8>(y[0x32]) +
                               static_cast<s8>(y[0x33]) * static_cast<s8>(y[0x33]);
                const int active_r2 =
                    (sf.caps.cstick == CStickKind::StockTwoZone) ? 2500 : sf.rc.cstick_r2;
                return r1 > active_r2 && r2 > active_r2;
              },
              false, false, true, false))
      {
        continue;
      }
    }

    if (!st_now.caps.buf_safe)
      return false;
    if (!all_no_clatter)
    {
      return false;
    }
    if (!all_no_articles)
    {
      return false;
    }

    if (!zero_hitlag)
      return false;

    auto locked_cstick_ok = [&](const OnlineFrameState& sf, const u8* x, const u8* y) -> bool {
      if (x[0x32] != y[0x32] || x[0x33] != y[0x33])
      {
        const int r1 = static_cast<s8>(x[0x32]) * static_cast<s8>(x[0x32]) +
                       static_cast<s8>(x[0x33]) * static_cast<s8>(x[0x33]);
        const int r2 = static_cast<s8>(y[0x32]) * static_cast<s8>(y[0x32]) +
                       static_cast<s8>(y[0x33]) * static_cast<s8>(y[0x33]);
        if (sf.caps.cstick == CStickKind::StockTwoZone)
        {
          if (VBrawlCStickNeutralEqual(static_cast<s8>(x[0x32]), static_cast<s8>(x[0x33]),
                                       static_cast<s8>(y[0x32]), static_cast<s8>(y[0x33])))
            return true;
          if (r1 > 2500 && r2 > 2500 && st_prev.ports[p].substick_smash_frames >= 2)
            return true;
          return false;
        }
        if (r1 >= sf.rc.cstick_r2 || r2 >= sf.rc.cstick_r2)
        {
          if (r1 > sf.rc.cstick_r2 && r2 > sf.rc.cstick_r2 &&
              st_prev.ports[p].substick_smash_frames >= 2)
            return true;
          return false;
        }
      }
      return true;
    };

    // These statuses can ignore an input while the controller still records it. Check
    // transition groups, animation progress and any other code that can read the pad.
    if (same_status && zero_iasa)
    {
      const bool grounded = same_sit && sit0 == 0;
      const bool attack =
          grounded &&
          ((IsNonJabGroundAtk(st0) && st_prev.ports[p].anim_frame >= 2.0f) ||
           (IsAtkMoreOrGrab(st0) && (st0 != 38 || st_prev.ports[p].anim_frame >= 3.0f)));
      const bool inactive = IsDeadStandbyEntry(st0);
      if (inactive || attack || IsUniversalPassiveLocked(st0) || IsLandDodgeLocked(st0) ||
          st0 == 25)
      {
        if (try_correction(
                [&](int, const OnlineFrameState& sf, const u8* x, const u8* y,
                    std::pair<float, float> fx, std::pair<float, float> fy, u16 bx, u16 by) {
                  // Landing after special fall can still read the vertical axis.
                  if (st0 == 25 && fx.second != fy.second)
                    return false;
                  return ((bx ^ by) & ~0x0F7Fu) == 0 && locked_cstick_ok(sf, x, y);
                },
                true, true, true, !inactive))
          continue;
      }
      if (all_hs2 && !(any_psa_mask & PSA_READS_BTN))
      {
        const u16 mask =
            grounded ? st_now.ports[p].hs_mask_nometeor : st_now.ports[p].hs_mask_always;
        if (mask != 0 &&
            try_correction([&](int, const OnlineFrameState&, const u8*, const u8*,
                               std::pair<float, float> fx, std::pair<float, float> fy, u16 bx,
                               u16 by) { return fx == fy && ((bx ^ by) & ~mask) == 0; },
                           true, grounded, false, false))
          continue;
      }
    }

    // Keep both vertical inputs away from the crouch and tap-jump thresholds.
    if (same_sit && same_status)
    {
      const bool air_ok = (sit0 == 2) && ((st0 >= 11 && st0 <= 16) || st0 == 51);
      const bool gnd_ok =
          (sit0 == 0) && (st0 == 0 || st0 == 5 || st0 == 6 || st0 == 22 || st0 == 23);
      if (air_ok || gnd_ok)
      {
        if (try_correction(
                [&](int, const OnlineFrameState& sf, const u8*, const u8*,
                    std::pair<float, float> fx, std::pair<float, float> fy, u16, u16) {
                  if (fx.first != fy.first)
                    return false;
                  const float y_hi = sf.rc.tap_jump_y - 0.05f;
                  const float y_lo = air_ok ? (-sf.rc.crouch_y + 0.12f) : (-sf.rc.crouch_y + 0.06f);
                  if (fx.second <= y_lo || fy.second <= y_lo)
                    return false;
                  if (fx.second >= y_hi || fy.second >= y_hi)
                    return false;
                  return true;
                },
                false, false, false, false))
        {
          continue;
        }
      }
    }

    return false;
  }

  // No writes until all ports have agreed and all destinations have been validated.
  const Guest g(system.GetMemory());
  for (const auto& [frame, patch] : local_patches)
  {
    const auto& slot = patch_journal[static_cast<size_t>(frame) % HISTORY_SIZE];
    if ((slot.frame == frame && slot.ports[patch.port]) || !CanApply(g, frame, patch))
      return false;
  }
  for (const auto& [frame, patch] : local_patches)
  {
    Remember(frame, patch);
    if (frame == f_last)
      Apply(system, patch);
  }
  return true;
}
}  // namespace Gprb::ControllerHistory
