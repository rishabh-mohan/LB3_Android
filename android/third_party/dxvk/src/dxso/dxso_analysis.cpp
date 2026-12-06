#include "dxso_analysis.h"

#include <cmath>
#include <cstdio>

namespace dxvk {

  static inline uint8_t maskToBits(DxsoRegMask m) {
    return uint8_t((m[0] ? 1u : 0u) | (m[1] ? 2u : 0u) | (m[2] ? 4u : 0u) | (m[3] ? 8u : 0u));
  }

  static inline uint8_t swizzleToBits(DxsoRegSwizzle s) {
    return uint8_t((s[0] << 0) | (s[1] << 2) | (s[2] << 4) | (s[3] << 6));
  }

  static inline uint8_t mapSwizzleMask(uint8_t activeMask, uint8_t sw) {
    uint8_t out = 0;
    for (uint32_t c = 0; c < 4; c++) {
      if (activeMask & (1u << c))
        out |= uint8_t(1u << ((sw >> (c * 2)) & 3u));
    }
    return out;
  }

  bool DxsoTinyVs::eval(
    const float*    vPos4,
    const float*    vTc04,
    const float*    vsConstsF,
          uint32_t  constVecCount,
          float     outPos[4],
          float     outTc0[4]) const {
    if (!valid || posInReg < 0)
      return false;

    float r[16][4] = {};
    float o[16][4] = {};
    float rasPos[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    bool  wrotePos = false;

    auto readSrc = [&](uint8_t type, uint16_t num, uint8_t swz, DxsoRegModifier mod, float dst[4]) -> bool {
      const float* base = nullptr;
      if (type == 0) {
        if (num >= 16) return false;
        base = r[num];
      } else if (type == 1) {
        if (int8_t(num) == posInReg && vPos4 != nullptr)
          base = vPos4;
        else if (int8_t(num) == tc0InReg && vTc04 != nullptr)
          base = vTc04;
        else
          return false;
      } else if (type == 2) {
        if (num < 32 && (defFMask & (1u << num)))
          base = defF[num].data();
        else if (num < constVecCount && vsConstsF != nullptr)
          base = vsConstsF + size_t(num) * 4;
        else
          return false;
      } else {
        return false;
      }
      for (uint32_t c = 0; c < 4; c++) {
        float val = base[(swz >> (c * 2)) & 3u];
        switch (mod) {
          case DxsoRegModifier::None:   break;
          case DxsoRegModifier::Neg:    val = -val; break;
          case DxsoRegModifier::Abs:    val = std::fabs(val); break;
          case DxsoRegModifier::AbsNeg: val = -std::fabs(val); break;
          default: return false;
        }
        dst[c] = val;
      }
      return true;
    };

    for (uint32_t i = 0; i < opCount; i++) {
      const auto& op = ops[i];
      float s[3][4];
      for (uint32_t k = 0; k < op.srcCount; k++) {
        if (!readSrc(op.srcType[k], op.srcNum[k], op.srcSwizzle[k], op.srcMod[k], s[k]))
          return false;
      }

      float res[4] = {};
      switch (op.opcode) {
        case DxsoOpcode::Mov:
          for (uint32_t c = 0; c < 4; c++) res[c] = s[0][c];
          break;
        case DxsoOpcode::Add:
          for (uint32_t c = 0; c < 4; c++) res[c] = s[0][c] + s[1][c];
          break;
        case DxsoOpcode::Sub:
          for (uint32_t c = 0; c < 4; c++) res[c] = s[0][c] - s[1][c];
          break;
        case DxsoOpcode::Mul:
          for (uint32_t c = 0; c < 4; c++) res[c] = s[0][c] * s[1][c];
          break;
        case DxsoOpcode::Mad:
          for (uint32_t c = 0; c < 4; c++) res[c] = s[0][c] * s[1][c] + s[2][c];
          break;
        default:
          return false;
      }

      if (op.dstSaturate) {
        for (uint32_t c = 0; c < 4; c++)
          res[c] = res[c] < 0.0f ? 0.0f : (res[c] > 1.0f ? 1.0f : res[c]);
      }

      float* d = nullptr;
      if (op.dstType == 0 && op.dstNum < 16)
        d = r[op.dstNum];
      else if (op.dstType == 1 && op.dstNum < 16) {
        d = o[op.dstNum];
        if (int8_t(op.dstNum) == posOutReg)
          wrotePos = true;
      } else if (op.dstType == 2) {
        d = rasPos;
        wrotePos = true;
      } else {
        return false;
      }

      for (uint32_t c = 0; c < 4; c++) {
        if (op.dstMask & (1u << c))
          d[c] = res[c];
      }
    }

    if (!wrotePos)
      return false;

    const float* pSrc = (posOutReg >= 0) ? o[posOutReg] : rasPos;
    for (uint32_t c = 0; c < 4; c++)
      outPos[c] = pSrc[c];

    if (outTc0 != nullptr) {
      if (tc0OutReg >= 0) {
        for (uint32_t c = 0; c < 4; c++)
          outTc0[c] = o[tc0OutReg][c];
      } else {
        for (uint32_t c = 0; c < 4; c++)
          outTc0[c] = 0.0f;
      }
    }
    return true;
  }

  DxsoAnalyzer::DxsoAnalyzer(
          DxsoAnalysisInfo& analysis,
    const DxsoProgramInfo&  programInfo)
    : m_analysis(&analysis)
    , m_programInfo(programInfo) { }

  void DxsoAnalyzer::processInstruction(
    const DxsoInstructionContext& ctx) {
    DxsoOpcode opcode = ctx.instruction.opcode;

    if (ctx.instructionIdx > m_maxInstIdx)
      m_maxInstIdx = ctx.instructionIdx;

    // Co-issued CNDs are issued before their parents,
    // except when the parent is a CND.
    if (opcode == DxsoOpcode::Cnd &&
        m_parentOpcode != DxsoOpcode::Cnd &&
        ctx.instruction.coissue) {
      m_analysis->coissues.push_back(ctx);
    }

    if (opcode == DxsoOpcode::TexKill)
      m_analysis->usesKill = true;

    if ((ctx.hasDst && ctx.dst.id.type == DxsoRegisterType::DepthOut)
     || opcode == DxsoOpcode::TexDepth
     || opcode == DxsoOpcode::TexM3x2Depth)
      m_analysis->writesDepth = true;

    if ((ctx.hasDst && ctx.dst.id.type == DxsoRegisterType::RasterizerOut && ctx.dst.id.num == RasterOutPointSize)
     || (opcode == DxsoOpcode::Dcl && ctx.dst.id.type == DxsoRegisterType::Output
      && ctx.dcl.semantic.usage == DxsoUsage::PointSize && ctx.dcl.semantic.usageIndex == 0))
      m_analysis->writesPointSize = true;

    if (opcode == DxsoOpcode::TexBem || opcode == DxsoOpcode::TexBemL)
      m_analysis->usesBumpEnv = true;

    if (opcode == DxsoOpcode::DsX
     || opcode == DxsoOpcode::DsY
     || opcode == DxsoOpcode::Tex
     || opcode == DxsoOpcode::TexCoord
     || opcode == DxsoOpcode::TexBem
     || opcode == DxsoOpcode::TexBemL
     || opcode == DxsoOpcode::TexReg2Ar
     || opcode == DxsoOpcode::TexReg2Gb
     || opcode == DxsoOpcode::TexM3x2Pad
     || opcode == DxsoOpcode::TexM3x2Tex
     || opcode == DxsoOpcode::TexM3x3Pad
     || opcode == DxsoOpcode::TexM3x3Tex
     || opcode == DxsoOpcode::TexM3x3Spec
     || opcode == DxsoOpcode::TexM3x3VSpec
     || opcode == DxsoOpcode::TexReg2Rgb
     || opcode == DxsoOpcode::TexDp3Tex
     || opcode == DxsoOpcode::TexM3x2Depth
     || opcode == DxsoOpcode::TexDp3
     || opcode == DxsoOpcode::TexM3x3
     || opcode == DxsoOpcode::TexDepth)
      m_analysis->usesDerivatives = true;

    const bool isPs = m_programInfo.type() == DxsoProgramTypes::PixelShader;
    const bool isVs = m_programInfo.type() == DxsoProgramTypes::VertexShader;

    // Capture inline def constants c0..c255 and i0..i31 for both VS & PS analysis.
    // Note: DxsoDecodeContext leaves ctx.hasDst == false on Def and Dcl.
    if (opcode == DxsoOpcode::Def && ctx.dst.id.type == DxsoRegisterType::Const) {
      if (ctx.dst.id.num < 32) {
        for (uint32_t i = 0; i < 4; i++)
          m_defF[ctx.dst.id.num][i] = ctx.def.float32[i];
        m_defFMask |= (1u << ctx.dst.id.num);
      }
      if (ctx.dst.id.num < 256)
        m_defFBitmask[ctx.dst.id.num >> 6] |= (uint64_t(1) << (ctx.dst.id.num & 63u));
    } else if (opcode == DxsoOpcode::DefI && ctx.dst.id.type == DxsoRegisterType::ConstInt) {
      if (ctx.dst.id.num < 32)
        m_defIBitmask |= (1u << ctx.dst.id.num);
    }

    // Track exact UBO constant registers referenced by this shader (excluding inline defs).
    if (opcode != DxsoOpcode::Dcl && opcode != DxsoOpcode::Def
     && opcode != DxsoOpcode::DefI && opcode != DxsoOpcode::DefB
     && opcode != DxsoOpcode::Nop && opcode != DxsoOpcode::Comment
     && opcode != DxsoOpcode::Phase && opcode != DxsoOpcode::End) {
      auto markConstReg = [&](const DxsoRegister& r, uint32_t rows) {
        if (r.id.type == DxsoRegisterType::Const) {
          if (r.hasRelative) {
            m_analysis->usesRelConst = true;
          } else {
            for (uint32_t k = 0; k < rows; k++) {
              uint32_t n = r.id.num + k;
              if (n >= 256) {
                m_analysis->usesRelConst = true;
              } else if (!(m_defFBitmask[n >> 6] & (uint64_t(1) << (n & 63u)))) {
                m_analysis->usedConstF[n >> 6] |= (uint64_t(1) << (n & 63u));
              }
            }
          }
        } else if (r.id.type == DxsoRegisterType::ConstInt) {
          if (r.hasRelative || r.id.num >= 32) {
            m_analysis->usesRelConst = true;
          } else if (!(m_defIBitmask & (1u << r.id.num))) {
            m_analysis->usedConstI |= (1u << r.id.num);
          }
        }
      };

      uint32_t matRows = 1;
      switch (opcode) {
        case DxsoOpcode::M3x2: matRows = 2; break;
        case DxsoOpcode::M3x3:
        case DxsoOpcode::M4x3: matRows = 3; break;
        case DxsoOpcode::M3x4:
        case DxsoOpcode::M4x4: matRows = 4; break;
        default: break;
      }

      for (uint32_t s = 0; s < ctx.srcCount && s < DxsoMaxOperandCount; s++)
        markConstReg(ctx.src[s], (s == 1) ? matRows : 1u);

      if (opcode == DxsoOpcode::TexKill && ctx.hasDst)
        markConstReg(ctx.dst, 1u);
    }

    // ---- Vertex shader tiny straight-line evaluator capture ----
    if (isVs && m_programInfo.majorVersion() >= 2) {
      if (opcode == DxsoOpcode::Dcl) {
        if (ctx.dst.id.type == DxsoRegisterType::Input && ctx.dst.id.num < 16) {
          if (ctx.dcl.semantic.usage == DxsoUsage::Position && ctx.dcl.semantic.usageIndex == 0)
            m_vsPosInReg = int8_t(ctx.dst.id.num);
          else if (ctx.dcl.semantic.usage == DxsoUsage::Texcoord && ctx.dcl.semantic.usageIndex == 0)
            m_vsTc0InReg = int8_t(ctx.dst.id.num);
        } else if (ctx.dst.id.type == DxsoRegisterType::Output && ctx.dst.id.num < 16) {
          if (ctx.dcl.semantic.usage == DxsoUsage::Position && ctx.dcl.semantic.usageIndex == 0)
            m_vsPosOutReg = int8_t(ctx.dst.id.num);
          else if (ctx.dcl.semantic.usage == DxsoUsage::Texcoord && ctx.dcl.semantic.usageIndex == 0)
            m_vsTc0OutReg = int8_t(ctx.dst.id.num);
        }
      } else if (opcode != DxsoOpcode::Def && opcode != DxsoOpcode::DefI && opcode != DxsoOpcode::DefB
              && opcode != DxsoOpcode::Nop && opcode != DxsoOpcode::Comment && opcode != DxsoOpcode::End) {
        if (m_vsOpCount < 16 && m_vsTinyOk) {
          const bool allowedOp = (opcode == DxsoOpcode::Mov || opcode == DxsoOpcode::Add
                               || opcode == DxsoOpcode::Sub || opcode == DxsoOpcode::Mul
                               || opcode == DxsoOpcode::Mad);
          uint8_t dstType = 255;
          if (ctx.hasDst && !ctx.dst.hasRelative && ctx.dst.shift == 0) {
            if (ctx.dst.id.type == DxsoRegisterType::Temp && ctx.dst.id.num < 16)
              dstType = 0;
            else if (ctx.dst.id.type == DxsoRegisterType::Output && ctx.dst.id.num < 16)
              dstType = 1;
            else if (ctx.dst.id.type == DxsoRegisterType::RasterizerOut && ctx.dst.id.num == RasterOutPosition)
              dstType = 2;
          }
          if (!allowedOp || ctx.instruction.predicated || dstType == 255 || ctx.srcCount > 3) {
            m_vsTinyOk = false;
          } else {
            DxsoTinyVsOp op = {};
            op.opcode      = opcode;
            op.dstType     = dstType;
            op.dstNum      = uint8_t(ctx.dst.id.num);
            op.dstMask     = maskToBits(ctx.dst.mask);
            op.dstSaturate = ctx.dst.saturate;
            op.srcCount    = uint8_t(ctx.srcCount);
            for (uint32_t s = 0; s < ctx.srcCount; s++) {
              const auto& sr = ctx.src[s];
              if (sr.hasRelative
               || (sr.modifier != DxsoRegModifier::None && sr.modifier != DxsoRegModifier::Neg
                && sr.modifier != DxsoRegModifier::Abs && sr.modifier != DxsoRegModifier::AbsNeg)) {
                m_vsTinyOk = false;
                break;
              }
              if (sr.id.type == DxsoRegisterType::Temp && sr.id.num < 16)
                op.srcType[s] = 0;
              else if (sr.id.type == DxsoRegisterType::Input && sr.id.num < 16)
                op.srcType[s] = 1;
              else if (sr.id.type == DxsoRegisterType::Const && sr.id.num < 256)
                op.srcType[s] = 2;
              else {
                m_vsTinyOk = false;
                break;
              }
              op.srcNum[s]     = uint16_t(sr.id.num);
              op.srcSwizzle[s] = swizzleToBits(sr.swizzle);
              op.srcMod[s]     = sr.modifier;
            }
            if (m_vsTinyOk)
              m_vsTinyOps[m_vsOpCount] = op;
          }
        } else {
          m_vsTinyOk = false;
        }
        m_vsOpCount++;
      }
    }

    // ---- Pixel shader simple-copy detection ----
    if (isPs && m_programInfo.majorVersion() >= 2) {
      if (opcode == DxsoOpcode::Dcl) {
        if (ctx.dst.id.type == DxsoRegisterType::Sampler && ctx.dst.id.num < 16) {
          if (ctx.dcl.textureType == DxsoTextureType::Texture2D)
            m_psSamp2DMask |= uint16_t(1u << ctx.dst.id.num);
        }
        else if ((ctx.dst.id.type == DxsoRegisterType::Input || ctx.dst.id.type == DxsoRegisterType::Texture)
              && ctx.dst.id.num < 16) {
          if (m_programInfo.majorVersion() == 2) {
            if (ctx.dst.id.type == DxsoRegisterType::Texture && ctx.dst.id.num == 0)
              m_psTc0RegMask |= uint16_t(1u << 0);
          } else if (ctx.dcl.semantic.usage == DxsoUsage::Texcoord && ctx.dcl.semantic.usageIndex == 0) {
            m_psTc0RegMask |= uint16_t(1u << ctx.dst.id.num);
          }
        }
      } else if (m_psCopyOk
              && opcode != DxsoOpcode::Nop && opcode != DxsoOpcode::Comment
              && opcode != DxsoOpcode::Phase && opcode != DxsoOpcode::End
              && opcode != DxsoOpcode::Def && opcode != DxsoOpcode::DefI && opcode != DxsoOpcode::DefB) {
        if (m_psCopyStage == 0
         && opcode == DxsoOpcode::Tex
         && ctx.instruction.specificData.texld == DxsoTexLdMode::Regular
         && !ctx.instruction.predicated && ctx.hasDst
         && maskToBits(ctx.dst.mask) == 0xFu
         && !ctx.dst.hasRelative && !ctx.dst.saturate && ctx.dst.shift == 0
         && ctx.srcCount >= 2
         && !ctx.src[0].hasRelative && ctx.src[0].modifier == DxsoRegModifier::None
         && ctx.src[0].swizzle[0] == 0 && ctx.src[0].swizzle[1] == 1
         && ((ctx.src[0].id.type == DxsoRegisterType::Input && m_programInfo.majorVersion() >= 3)
          || (ctx.src[0].id.type == DxsoRegisterType::Texture && m_programInfo.majorVersion() == 2))
         && ctx.src[0].id.num < 16 && (m_psTc0RegMask & (1u << ctx.src[0].id.num))
         && ctx.src[1].id.type == DxsoRegisterType::Sampler
         && ctx.src[1].id.num < 16 && (m_psSamp2DMask & (1u << ctx.src[1].id.num))) {
          m_psCopySamp = uint8_t(ctx.src[1].id.num);
          m_psCopyTc   = uint8_t(ctx.src[0].id.num);
          if (ctx.dst.id.type == DxsoRegisterType::ColorOut && ctx.dst.id.num == 0) {
            m_psCopyStage = 2;
          } else if (ctx.dst.id.type == DxsoRegisterType::Temp && ctx.dst.id.num < 32) {
            m_psCopyTempReg = uint8_t(ctx.dst.id.num);
            m_psCopyStage   = 1;
          } else {
            m_psCopyOk = false;
          }
        } else if (m_psCopyStage == 1
                && opcode == DxsoOpcode::Mov
                && !ctx.instruction.predicated && ctx.hasDst
                && ctx.dst.id.type == DxsoRegisterType::ColorOut && ctx.dst.id.num == 0
                && maskToBits(ctx.dst.mask) == 0xFu
                && !ctx.dst.hasRelative && !ctx.dst.saturate && ctx.dst.shift == 0
                && ctx.srcCount >= 1
                && ctx.src[0].id.type == DxsoRegisterType::Temp && ctx.src[0].id.num == m_psCopyTempReg
                && !ctx.src[0].hasRelative && ctx.src[0].modifier == DxsoRegModifier::None
                && ctx.src[0].swizzle == IdentitySwizzle) {
          m_psCopyStage = 2;
        } else {
          m_psCopyOk = false;
        }
      }
    }

    // ---- SM2/3 VS & PS rsq+rcp -> sqrt fusion and straight-line SSA eligibility ----
    if ((isPs || isVs) && m_programInfo.majorVersion() >= 2) {
      if (opcode == DxsoOpcode::If || opcode == DxsoOpcode::Ifc
       || opcode == DxsoOpcode::Loop || opcode == DxsoOpcode::Rep) {
        m_cfDepth++;
      } else if (opcode == DxsoOpcode::EndIf
              || opcode == DxsoOpcode::EndLoop || opcode == DxsoOpcode::EndRep) {
        if (m_cfDepth > 0) m_cfDepth--;
      }

      const bool isTexOp = (opcode == DxsoOpcode::Tex
                         || opcode == DxsoOpcode::TexLdd
                         || opcode == DxsoOpcode::TexLdl
                         || opcode == DxsoOpcode::TexBem
                         || opcode == DxsoOpcode::TexBemL
                         || opcode == DxsoOpcode::TexReg2Ar
                         || opcode == DxsoOpcode::TexReg2Gb
                         || opcode == DxsoOpcode::TexReg2Rgb
                         || opcode == DxsoOpcode::TexDp3Tex
                         || opcode == DxsoOpcode::TexM3x2Tex
                         || opcode == DxsoOpcode::TexM3x3Tex
                         || opcode == DxsoOpcode::TexM3x3Spec
                         || opcode == DxsoOpcode::TexM3x3VSpec);

      const bool isNonOp = (opcode == DxsoOpcode::Dcl || opcode == DxsoOpcode::Def
                         || opcode == DxsoOpcode::DefI || opcode == DxsoOpcode::DefB
                         || opcode == DxsoOpcode::Nop || opcode == DxsoOpcode::Comment
                         || opcode == DxsoOpcode::Phase || opcode == DxsoOpcode::End);

      if (!isNonOp) {
        InstInfo ii = {};
        ii.instIdx       = ctx.instructionIdx;
        ii.opcode        = opcode;
        ii.unconditional = (m_cfDepth == 0) && !ctx.instruction.predicated;
        ii.rsqDstComp    = -1;
        ii.rcpSrcReg     = -1;
        ii.rcpSrcComp    = -1;
        ii.isCfBarrier   = (opcode == DxsoOpcode::If || opcode == DxsoOpcode::Ifc
                         || opcode == DxsoOpcode::Else || opcode == DxsoOpcode::EndIf
                         || opcode == DxsoOpcode::Loop || opcode == DxsoOpcode::EndLoop
                         || opcode == DxsoOpcode::Rep || opcode == DxsoOpcode::EndRep
                         || opcode == DxsoOpcode::Break || opcode == DxsoOpcode::BreakC
                         || opcode == DxsoOpcode::Call || opcode == DxsoOpcode::CallNz
                         || opcode == DxsoOpcode::Ret || opcode == DxsoOpcode::Label);

        if (ii.isCfBarrier)
          m_hasCf = true;
        if (ctx.instruction.predicated || opcode == DxsoOpcode::SetP)
          m_hasPred = true;
        if (opcode == DxsoOpcode::TexBem || opcode == DxsoOpcode::TexBemL
         || opcode == DxsoOpcode::TexCoord || opcode == DxsoOpcode::TexReg2Ar
         || opcode == DxsoOpcode::TexReg2Gb || opcode == DxsoOpcode::TexReg2Rgb
         || opcode == DxsoOpcode::TexDp3Tex || opcode == DxsoOpcode::TexM3x2Tex
         || opcode == DxsoOpcode::TexM3x3Tex || opcode == DxsoOpcode::TexM3x3Spec
         || opcode == DxsoOpcode::TexM3x3VSpec || opcode == DxsoOpcode::TexDepth
         || opcode == DxsoOpcode::TexM3x2Depth)
          m_hasUnsupportedSsa = true;

        if (ctx.hasDst) {
          const auto dt = ctx.dst.id.type;
          if (ctx.dst.hasRelative
           && (dt == DxsoRegisterType::Temp || dt == DxsoRegisterType::Input
            || dt == DxsoRegisterType::Output || dt == DxsoRegisterType::ColorOut
            || dt == DxsoRegisterType::AttributeOut || dt == DxsoRegisterType::RasterizerOut))
            m_hasRelIoOrTemp = true;
          if ((dt == DxsoRegisterType::Temp && ctx.dst.id.num >= 32)
           || (dt == DxsoRegisterType::ColorOut && ctx.dst.id.num >= 4)
           || ((dt == DxsoRegisterType::Output || dt == DxsoRegisterType::AttributeOut) && ctx.dst.id.num >= 16))
            m_hasUnsupportedSsa = true;
        }

        if (ctx.hasDst && ctx.dst.id.type == DxsoRegisterType::Temp && ctx.dst.id.num < 32) {
          ii.dstReg  = uint8_t(ctx.dst.id.num);
          ii.dstMask = maskToBits(ctx.dst.mask);
        } else {
          ii.dstReg  = 0xFF;
          ii.dstMask = ctx.hasDst ? maskToBits(ctx.dst.mask) : 0u;
        }

        for (uint32_t s = 0; s < ctx.srcCount && s < DxsoMaxOperandCount; s++) {
          const auto& sr = ctx.src[s];
          const auto st = sr.id.type;
          if (sr.hasRelative
           && (st == DxsoRegisterType::Temp || st == DxsoRegisterType::Input
            || st == DxsoRegisterType::Texture || st == DxsoRegisterType::PixelTexcoord
            || st == DxsoRegisterType::Output || st == DxsoRegisterType::ColorOut
            || st == DxsoRegisterType::AttributeOut))
            m_hasRelIoOrTemp = true;
          if (st == DxsoRegisterType::Output || st == DxsoRegisterType::ColorOut
           || st == DxsoRegisterType::AttributeOut || st == DxsoRegisterType::DepthOut
           || (st == DxsoRegisterType::RasterizerOut && sr.id.num == RasterOutPosition)
           || (st == DxsoRegisterType::Temp && sr.id.num >= 32))
            m_hasUnsupportedSsa = true;
          if (st == DxsoRegisterType::MiscType) {
            if (sr.id.num == MiscTypePosition)
              m_analysis->usesVPos = true;
            else if (sr.id.num == MiscTypeFace)
              m_analysis->usesVFace = true;
          }
        }

        // Detect single-lane temp Rsq & temp-reading Rcp eligible for rsq+rcp -> sqrt fusion.
        if (opcode == DxsoOpcode::Rsq
         && ctx.hasDst && !ctx.instruction.predicated
         && !ctx.dst.hasRelative && !ctx.dst.saturate && ctx.dst.shift == 0
         && ii.dstReg < 32) {
          uint8_t m = ii.dstMask;
          if (m == 1u || m == 2u || m == 4u || m == 8u) {
            ii.rsqDstComp = (m == 1u) ? 0 : (m == 2u ? 1 : (m == 4u ? 2 : 3));
          }
        } else if (opcode == DxsoOpcode::Rcp
                && ctx.hasDst && !ctx.instruction.predicated && !ctx.dst.hasRelative
                && ii.dstMask != 0 && ctx.srcCount >= 1
                && ctx.src[0].id.type == DxsoRegisterType::Temp && ctx.src[0].id.num < 32
                && !ctx.src[0].hasRelative && ctx.src[0].modifier == DxsoRegModifier::None) {
          int8_t commonComp = -1;
          bool allSame = true;
          for (uint32_t c = 0; c < 4; c++) {
            if (ii.dstMask & (1u << c)) {
              int8_t sc = int8_t(ctx.src[0].swizzle[c]);
              if (commonComp < 0)
                commonComp = sc;
              else if (commonComp != sc)
                allSame = false;
            }
          }
          if (allSame && commonComp >= 0) {
            ii.rcpSrcReg  = int8_t(ctx.src[0].id.num);
            ii.rcpSrcComp = commonComp;
          }
        }

        auto addSrcTemp = [&](const DxsoRegister& s, uint8_t fixedMask) {
          if (s.id.type == DxsoRegisterType::Temp && s.id.num < 32 && ii.srcCount < 4) {
            uint8_t k = ii.srcCount++;
            ii.srcReg[k]       = uint8_t(s.id.num);
            ii.srcSwizzle[k]   = swizzleToBits(s.swizzle);
            ii.srcFixedMask[k] = fixedMask;
          }
        };

        if (isTexOp) {
          if (ctx.srcCount >= 1) {
            uint8_t coordBase = (opcode == DxsoOpcode::Tex
                              && ctx.instruction.specificData.texld == DxsoTexLdMode::Regular)
                              ? 0x7u : 0xFu;
            addSrcTemp(ctx.src[0], mapSwizzleMask(coordBase, swizzleToBits(ctx.src[0].swizzle)));
          }
          if (opcode == DxsoOpcode::TexLdd && ctx.srcCount >= 4) {
            addSrcTemp(ctx.src[2], mapSwizzleMask(0x7u, swizzleToBits(ctx.src[2].swizzle)));
            addSrcTemp(ctx.src[3], mapSwizzleMask(0x7u, swizzleToBits(ctx.src[3].swizzle)));
          }
        } else if (opcode == DxsoOpcode::TexKill) {
          ii.dstReg = 0xFF;
          if (ctx.hasDst && ctx.dst.id.type == DxsoRegisterType::Temp && ctx.dst.id.num < 32)
            addSrcTemp(ctx.dst, maskToBits(ctx.dst.mask));
        } else if (opcode == DxsoOpcode::Ifc || opcode == DxsoOpcode::BreakC) {
          ii.dstReg = 0xFF;
          if (ctx.srcCount >= 1) addSrcTemp(ctx.src[0], mapSwizzleMask(0x1u, swizzleToBits(ctx.src[0].swizzle)));
          if (ctx.srcCount >= 2) addSrcTemp(ctx.src[1], mapSwizzleMask(0x1u, swizzleToBits(ctx.src[1].swizzle)));
        } else if (opcode == DxsoOpcode::SetP) {
          ii.dstReg = 0xFF;
          uint8_t dm = maskToBits(ctx.dst.mask);
          if (ctx.srcCount >= 1) addSrcTemp(ctx.src[0], mapSwizzleMask(dm, swizzleToBits(ctx.src[0].swizzle)));
          if (ctx.srcCount >= 2) addSrcTemp(ctx.src[1], mapSwizzleMask(dm, swizzleToBits(ctx.src[1].swizzle)));
        } else {
          const bool laneWise = (opcode == DxsoOpcode::Mov || opcode == DxsoOpcode::Mova
                              || opcode == DxsoOpcode::Add || opcode == DxsoOpcode::Sub
                              || opcode == DxsoOpcode::Mad || opcode == DxsoOpcode::Mul
                              || opcode == DxsoOpcode::Rcp || opcode == DxsoOpcode::Rsq
                              || opcode == DxsoOpcode::Min || opcode == DxsoOpcode::Max
                              || opcode == DxsoOpcode::Slt || opcode == DxsoOpcode::Sge
                              || opcode == DxsoOpcode::Exp || opcode == DxsoOpcode::ExpP
                              || opcode == DxsoOpcode::Log || opcode == DxsoOpcode::LogP
                              || opcode == DxsoOpcode::Pow || opcode == DxsoOpcode::Abs
                              || opcode == DxsoOpcode::Sgn || opcode == DxsoOpcode::Lrp
                              || opcode == DxsoOpcode::Frc || opcode == DxsoOpcode::Cmp
                              || opcode == DxsoOpcode::Cnd || opcode == DxsoOpcode::DsX
                              || opcode == DxsoOpcode::DsY);
          for (uint32_t i = 0; i < ctx.srcCount && i < DxsoMaxOperandCount; i++) {
            uint8_t fixed = 0;
            if (!laneWise) {
              uint8_t baseMask = 0xFu;
              if (opcode == DxsoOpcode::Dp3 || opcode == DxsoOpcode::Crs)
                baseMask = 0x7u;
              else if (opcode == DxsoOpcode::Nrm)
                baseMask = uint8_t(0x7u | ii.dstMask);
              else if (opcode == DxsoOpcode::Dp2Add)
                baseMask = (i < 2) ? 0x3u : 0x1u;
              else if (opcode == DxsoOpcode::SinCos)
                baseMask = 0x1u;
              fixed = mapSwizzleMask(baseMask, swizzleToBits(ctx.src[i].swizzle));
            }
            addSrcTemp(ctx.src[i], fixed);
          }
        }

        m_insts.push_back(ii);
      }
    }

    m_parentOpcode = ctx.instruction.opcode;
  }

  void DxsoAnalyzer::finalize(size_t tokenCount) {
    m_analysis->bytecodeByteLength = tokenCount * sizeof(uint32_t);

    const bool isVs = m_programInfo.type() == DxsoProgramTypes::VertexShader;
    const bool isPs = m_programInfo.type() == DxsoProgramTypes::PixelShader;

    if (isVs && m_programInfo.majorVersion() >= 2) {
      if (m_vsTinyOk && m_vsOpCount > 0 && m_vsOpCount <= 16 && m_vsPosInReg >= 0) {
        auto& tv = m_analysis->tinyVs;
        tv.valid     = true;
        tv.posInReg  = m_vsPosInReg;
        tv.tc0InReg  = m_vsTc0InReg;
        tv.posOutReg = m_vsPosOutReg;
        tv.tc0OutReg = (m_programInfo.majorVersion() == 2 && m_vsTc0OutReg < 0) ? 0 : m_vsTc0OutReg;
        tv.defFMask  = m_defFMask;
        tv.defF      = m_defF;
        tv.opCount   = m_vsOpCount;
        tv.ops       = m_vsTinyOps;
      }
    }

    if (isPs && m_programInfo.majorVersion() >= 2 && m_psCopyOk && m_psCopyStage == 2
     && !m_analysis->usesKill && !m_analysis->writesDepth) {
      m_analysis->isSimpleCopyPs = true;
      m_analysis->simpleCopySamp = m_psCopySamp;
      m_analysis->simpleCopyTc   = m_psCopyTc;
    }

    if ((!isPs && !isVs) || m_programInfo.majorVersion() < 2
     || !m_analysis->coissues.empty() || m_insts.empty())
      return;

    // Straight-line basic-block rsq + rcp -> sqrt fusion (SM2/3 lacks a native sqrt op).
    m_analysis->rsqToSqrt.assign(m_maxInstIdx + 1, 0u);
    {
      std::array<std::array<int32_t, 4>, 32> pendingRsq;
      std::array<std::array<int32_t, 4>, 32> candRcp;
      for (uint32_t r = 0; r < 32; r++) {
        pendingRsq[r].fill(-1);
        candRcp[r].fill(-1);
      }

      auto clearAllPending = [&]() {
        for (uint32_t r = 0; r < 32; r++) {
          pendingRsq[r].fill(-1);
          candRcp[r].fill(-1);
        }
      };

      auto commitIfFused = [&](uint32_t r, uint32_t c) {
        if (pendingRsq[r][c] >= 0 && candRcp[r][c] >= 0) {
          size_t rsqPos = size_t(pendingRsq[r][c]);
          size_t rcpPos = size_t(candRcp[r][c]);
          if (m_insts[rsqPos].instIdx < m_analysis->rsqToSqrt.size()
           && m_insts[rcpPos].instIdx < m_analysis->rsqToSqrt.size()) {
            m_analysis->rsqToSqrt[m_insts[rsqPos].instIdx] = 1u;
            m_analysis->rsqToSqrt[m_insts[rcpPos].instIdx] = 2u;
          }
        }
        pendingRsq[r][c] = -1;
        candRcp[r][c]    = -1;
      };

      for (size_t idx = 0; idx < m_insts.size(); idx++) {
        const auto& ii = m_insts[idx];

        if (ii.isCfBarrier) {
          clearAllPending();
          continue;
        }

        // First inspect all temp source reads of instruction `idx`.
        for (uint32_t k = 0; k < ii.srcCount; k++) {
          uint32_t r = ii.srcReg[k];
          uint8_t readMask = ii.srcFixedMask[k]
            ? ii.srcFixedMask[k]
            : (ii.dstMask ? mapSwizzleMask(ii.dstMask, ii.srcSwizzle[k]) : 0xFu);
          for (uint32_t c = 0; c < 4; c++) {
            if (!(readMask & (1u << c)))
              continue;
            if (pendingRsq[r][c] < 0)
              continue;
            if (k == 0 && ii.rcpSrcReg == int8_t(r) && ii.rcpSrcComp == int8_t(c) && candRcp[r][c] < 0) {
              candRcp[r][c] = int32_t(idx);
            } else {
              // Any non-rcp read or second read invalidates fusion for (r, c).
              pendingRsq[r][c] = -1;
              candRcp[r][c]    = -1;
            }
          }
        }

        // Next inspect temp writes of instruction `idx`.
        if (ii.dstReg < 32) {
          uint32_t r = ii.dstReg;
          for (uint32_t c = 0; c < 4; c++) {
            if (!(ii.dstMask & (1u << c)))
              continue;
            if (ii.unconditional) {
              commitIfFused(r, c);
            } else {
              pendingRsq[r][c] = -1;
              candRcp[r][c]    = -1;
            }
          }
          if (ii.rsqDstComp >= 0 && ii.unconditional) {
            pendingRsq[r][ii.rsqDstComp] = int32_t(idx);
            candRcp[r][ii.rsqDstComp]    = -1;
          }
        }
      }

      // End of shader at cfDepth == 0: dead temp lanes are never read again.
      if (m_cfDepth == 0) {
        for (uint32_t r = 0; r < 32; r++)
          for (uint32_t c = 0; c < 4; c++)
            commitIfFused(r, c);
      }
    }

    if (!m_hasCf && !m_hasPred && !m_hasRelIoOrTemp && !m_hasUnsupportedSsa)
      m_analysis->canUseSsa = true;
  }

}