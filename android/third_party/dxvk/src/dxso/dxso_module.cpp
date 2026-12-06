#include "dxso_module.h"

#include "dxso_code.h"
#include "dxso_compiler.h"

#include <memory>

namespace dxvk {

  DxsoModule::DxsoModule(DxsoReader& reader)
    : m_header( reader )
    , m_code  ( reader ) { }

  DxsoAnalysisInfo DxsoModule::analyze() {
    DxsoAnalysisInfo info;

    DxsoAnalyzer analyzer(info, m_header.info());

    this->runAnalyzer(analyzer, m_code.iter());

    return info;
  }

  DxsoPermutations DxsoModule::compile(
    const DxsoModuleInfo&     moduleInfo,
    const std::string&        fileName,
    const DxsoAnalysisInfo&   analysis,
    const D3D9ConstantLayout& layout) {
    DxsoPermutations permutations = { };
    const bool isVs = m_header.info().type() == DxsoProgramTypes::VertexShader;
    const bool isPs = m_header.info().type() == DxsoProgramTypes::PixelShader;

    if (isVs) {
      // Fast default VS without ClipDistance[6] or unused BuiltInPointSize output.
      auto compiler = std::make_unique<DxsoCompiler>(
        fileName, moduleInfo,
        m_header.info(), analysis,
        layout, false, false, false);

      this->runCompiler(*compiler, m_code.iter());
      m_isgn         = compiler->isgn();
      m_meta         = compiler->meta();
      m_constants    = compiler->constants();
      m_usedSamplers = compiler->usedSamplers();
      m_usedRTs      = compiler->usedRTs();
      compiler->finalize();
      permutations[D3D9ShaderPermutations::None] = compiler->compile()[D3D9ShaderPermutations::None];

      // Clipped VS variant (only bound when D3DRS_CLIPPLANEENABLE != 0; also includes PointSize).
      auto clipCompiler = std::make_unique<DxsoCompiler>(
        fileName + "_clip", moduleInfo,
        m_header.info(), analysis,
        layout, false, true, true);
      this->runCompiler(*clipCompiler, m_code.iter());
      clipCompiler->finalize();
      permutations[D3D9ShaderPermutations::ClipPlane] = clipCompiler->compile()[D3D9ShaderPermutations::None];

      // PointSize VS variant (only bound when drawing D3DPT_POINTLIST).
      auto ptCompiler = std::make_unique<DxsoCompiler>(
        fileName + "_pt", moduleInfo,
        m_header.info(), analysis,
        layout, false, false, true);
      this->runCompiler(*ptCompiler, m_code.iter());
      ptCompiler->finalize();
      permutations[D3D9ShaderPermutations::PointSize] = ptCompiler->compile()[D3D9ShaderPermutations::None];
      return permutations;
    }

    if (isPs) {
      // Fast default PS without AlphaTest switch or gl_PointCoord (enables EarlyFragmentTests / LRZ
      // when !usesKill && !writesDepth, and enables direct-I/O SSA on all SM2/3 PS including usesKill).
      auto fastCompiler = std::make_unique<DxsoCompiler>(
        fileName, moduleInfo,
        m_header.info(), analysis,
        layout, false, false, false);

      this->runCompiler(*fastCompiler, m_code.iter());
      m_isgn         = fastCompiler->isgn();
      m_meta         = fastCompiler->meta();
      m_constants    = fastCompiler->constants();
      m_usedSamplers = fastCompiler->usedSamplers();
      m_usedRTs      = fastCompiler->usedRTs();
      fastCompiler->finalize();
      permutations[D3D9ShaderPermutations::None] = fastCompiler->compile()[D3D9ShaderPermutations::None];

      // AlphaTest + FlatShade + PointSprite variants (with emitPsProcessing alpha test & PointCoord).
      auto atCompiler = std::make_unique<DxsoCompiler>(
        fileName + "_at", moduleInfo,
        m_header.info(), analysis,
        layout, true, false, true);
      this->runCompiler(*atCompiler, m_code.iter());
      atCompiler->finalize();
      auto atPerms = atCompiler->compile();
      permutations[D3D9ShaderPermutations::AlphaTest] = atPerms[D3D9ShaderPermutations::None];
      permutations[D3D9ShaderPermutations::FlatShade] = atPerms[D3D9ShaderPermutations::FlatShade];
      return permutations;
    }

    // Fallback PS (shader uses texkill or writes oDepth): alpha test & PointCoord already included in None.
    auto compiler = std::make_unique<DxsoCompiler>(
      fileName, moduleInfo,
      m_header.info(), analysis,
      layout, true, false, true);

    this->runCompiler(*compiler, m_code.iter());
    m_isgn = compiler->isgn();

    m_meta         = compiler->meta();
    m_constants    = compiler->constants();
    m_usedSamplers = compiler->usedSamplers();
    m_usedRTs      = compiler->usedRTs();

    compiler->finalize();

    permutations = compiler->compile();
    permutations[D3D9ShaderPermutations::AlphaTest] = permutations[D3D9ShaderPermutations::None];
    return permutations;
  }

  void DxsoModule::runAnalyzer(
          DxsoAnalyzer&       analyzer,
          DxsoCodeIter        iter) const {
    DxsoCodeIter start = iter;

    DxsoDecodeContext decoder(m_header.info());

    while (decoder.decodeInstruction(iter))
      analyzer.processInstruction(
        decoder.getInstructionContext());

    size_t tokenCount = size_t(iter.ptrAt(0) - start.ptrAt(0));

    // We need to account for the header token in the bytecode size...

    // At this point, start is offset by the header due to us this being
    // a *code* iterator, and not the general reader class.
    // [start token] ^(start caret)^ [frog rendering code] [end token] ^(end caret)^
    // where the tokenCount above is inbetween the start and end carets.

    // We need to account for this otherwise it will show up as us not
    // accounting for the *end* token in GetFunction due to the total size being
    // offset by -1.
    // [start token] [frog rendering code] (end of tokenCount) [end token]
    tokenCount += 1;

    analyzer.finalize(tokenCount);
  }

  void DxsoModule::runCompiler(
          DxsoCompiler&       compiler,
          DxsoCodeIter        iter) const {
    DxsoDecodeContext decoder(m_header.info());

    while (decoder.decodeInstruction(iter))
      compiler.processInstruction(
        decoder.getInstructionContext());
  }

}