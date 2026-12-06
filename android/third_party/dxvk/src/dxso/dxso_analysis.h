#pragma once

#include <array>
#include <string>
#include <vector>

#include "dxso_modinfo.h"
#include "dxso_decoder.h"

namespace dxvk {

  struct DxsoTinyVsOp {
    DxsoOpcode      opcode;
    uint8_t         dstType;     // 0=Temp, 1=Output, 2=RasterOutPos
    uint8_t         dstNum;
    uint8_t         dstMask;
    bool            dstSaturate;
    uint8_t         srcCount;
    uint8_t         srcType[3];  // 0=Temp, 1=Input, 2=Const
    uint16_t        srcNum[3];
    uint8_t         srcSwizzle[3];
    DxsoRegModifier srcMod[3];
  };

  struct DxsoTinyVs {
    bool     valid       = false;
    int8_t   posInReg    = -1;
    int8_t   tc0InReg    = -1;
    int8_t   posOutReg   = -1; // -1 if SM2 RasterOutPosition
    int8_t   tc0OutReg   = -1;
    uint32_t defFMask    = 0;
    std::array<std::array<float, 4>, 32> defF = {};
    uint32_t opCount     = 0;
    std::array<DxsoTinyVsOp, 16> ops = {};

    bool eval(
      const float*    vPos4,
      const float*    vTc04,
      const float*    vsConstsF,
            uint32_t  constVecCount,
            float     outPos[4],
            float     outTc0[4]) const;
  };

  struct DxsoAnalysisInfo {
    uint32_t bytecodeByteLength = 0;

    bool usesDerivatives      = false;
    bool usesKill             = false;
    bool writesDepth          = false;
    bool writesPointSize      = false;
    bool usesBumpEnv          = false;

    // Pixel shader: pure 1-sample passthrough copy (texld oC0, v[tc], s[samp]).
    bool     isSimpleCopyPs   = false;
    uint8_t  simpleCopySamp   = 0;
    uint8_t  simpleCopyTc     = 0;

    // Vertex shader: straight-line tiny VS evaluator for fullscreen discard / copy verification.
    DxsoTinyVs  tinyVs;

    // Per-instruction rsq+rcp -> sqrt fusion tag indexed by instructionIdx:
    // 0 = normal, 1 = rsq stashes fabs(src), 2 = rcp emits sqrt(stashed).
    std::vector<uint8_t> rsqToSqrt;

    // Straight-line SM2/3 VS & PS pure-FP32 SSA + direct I/O eligibility.
    bool canUseSsa = false;
    bool usesVPos  = false;
    bool usesVFace = false;

    // Exact uniform constant usage for sparse explicit-offset cbuffer_t emission.
    bool                    usesRelConst = false;
    std::array<uint64_t, 4> usedConstF   = {};
    uint32_t                usedConstI   = 0;

    std::vector<DxsoInstructionContext> coissues;
  };

  class DxsoAnalyzer {

  public:

    DxsoAnalyzer(
            DxsoAnalysisInfo& analysis,
      const DxsoProgramInfo&  programInfo);

    /**
     * \brief Processes a single instruction
     * \param [in] ins The instruction
     */
    void processInstruction(
      const DxsoInstructionContext& ctx);

    void finalize(size_t tokenCount);

  private:

    struct InstInfo {
      uint32_t   instIdx;
      DxsoOpcode opcode;
      uint8_t    dstReg;        // 0..31 temp, 0xFF other
      uint8_t    dstMask;       // 4-bit write mask
      uint8_t    srcCount;      // up to 4 temp sources
      uint8_t    srcReg[4];
      uint8_t    srcSwizzle[4];
      uint8_t    srcFixedMask[4];
      int8_t     rsqDstComp;    // 0..3 if eligible single-lane temp rsq, else -1
      int8_t     rcpSrcReg;     // 0..31 if eligible temp rcp reading single component, else -1
      int8_t     rcpSrcComp;    // 0..3 component read by eligible rcp, else -1
      bool       unconditional;
      bool       isCfBarrier;
    };

    DxsoAnalysisInfo*    m_analysis = nullptr;
    DxsoProgramInfo      m_programInfo;
    DxsoOpcode           m_parentOpcode = DxsoOpcode::Nop;

    uint32_t              m_cfDepth = 0;
    uint32_t              m_maxInstIdx = 0;
    std::vector<InstInfo> m_insts;

    // Simple-copy PS detection state
    bool     m_psCopyOk        = true;
    uint32_t m_psCopyStage     = 0; // 0=none, 1=texld->temp, 2=done(oC0 written)
    uint8_t  m_psCopyTempReg   = 0;
    uint8_t  m_psCopySamp      = 0;
    uint8_t  m_psCopyTc        = 0;
    uint16_t m_psTc0RegMask    = 0;
    uint16_t m_psSamp2DMask    = 0;

    // Straight-line VS & PS pure-FP32 SSA eligibility tracking
    bool     m_hasCf             = false;
    bool     m_hasPred           = false;
    bool     m_hasRelIoOrTemp    = false;
    bool     m_hasUnsupportedSsa = false;

    // Tiny straight-line VS capture state
    bool     m_vsTinyOk        = true;
    int8_t   m_vsPosInReg      = -1;
    int8_t   m_vsTc0InReg      = -1;
    int8_t   m_vsPosOutReg     = -1;
    int8_t   m_vsTc0OutReg     = -1;
    uint32_t m_vsOpCount       = 0;
    std::array<std::array<float, 4>, 32> m_defF = {};
    uint32_t m_defFMask        = 0;
    std::array<uint64_t, 4> m_defFBitmask = {};
    uint32_t m_defIBitmask     = 0;
    std::array<DxsoTinyVsOp, 16> m_vsTinyOps = {};

  };

}