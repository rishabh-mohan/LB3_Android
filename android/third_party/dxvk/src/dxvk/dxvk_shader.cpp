#include "dxvk_shader.h"

#include <algorithm>
#include <cstring>
#include <queue>
#include <unordered_map>
#include <unordered_set>

namespace dxvk {
  
  DxvkShaderConstData::DxvkShaderConstData()
  : m_size(0), m_data(nullptr) {

  }


  DxvkShaderConstData::DxvkShaderConstData(
          size_t                dwordCount,
    const uint32_t*             dwordArray)
  : m_size(dwordCount), m_data(new uint32_t[dwordCount]) {
    for (size_t i = 0; i < dwordCount; i++)
      m_data[i] = dwordArray[i];
  }


  DxvkShaderConstData::DxvkShaderConstData(DxvkShaderConstData&& other)
  : m_size(other.m_size), m_data(other.m_data) {
    other.m_size = 0;
    other.m_data = nullptr;
  }


  DxvkShaderConstData& DxvkShaderConstData::operator = (DxvkShaderConstData&& other) {
    delete[] m_data;
    this->m_size = other.m_size;
    this->m_data = other.m_data;
    other.m_size = 0;
    other.m_data = nullptr;
    return *this;
  }


  DxvkShaderConstData::~DxvkShaderConstData() {
    delete[] m_data;
  }


  DxvkShaderModule::DxvkShaderModule()
  : m_vkd(nullptr), m_stage() {

  }


  DxvkShaderModule::DxvkShaderModule(DxvkShaderModule&& other)
  : m_vkd(std::move(other.m_vkd)) {
    this->m_stage = other.m_stage;
    other.m_stage = VkPipelineShaderStageCreateInfo();
  }


  DxvkShaderModule::DxvkShaderModule(
    const Rc<vk::DeviceFn>&     vkd,
    const Rc<DxvkShader>&       shader,
    const SpirvCodeBuffer&      code)
  : m_vkd(vkd), m_stage() {
    m_stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    m_stage.pNext = nullptr;
    m_stage.flags = 0;
    m_stage.stage = shader->stage();
    m_stage.module = VK_NULL_HANDLE;
    m_stage.pName = "main";
    m_stage.pSpecializationInfo = nullptr;

    VkShaderModuleCreateInfo info;
    info.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    info.pNext    = nullptr;
    info.flags    = 0;
    info.codeSize = code.size();
    info.pCode    = code.data();
    
    if (m_vkd->vkCreateShaderModule(m_vkd->device(), &info, nullptr, &m_stage.module) != VK_SUCCESS)
      throw DxvkError("DxvkComputePipeline::DxvkComputePipeline: Failed to create shader module");
  }
  
  
  DxvkShaderModule::~DxvkShaderModule() {
    if (m_vkd != nullptr) {
      m_vkd->vkDestroyShaderModule(
        m_vkd->device(), m_stage.module, nullptr);
    }
  }
  
  
  DxvkShaderModule& DxvkShaderModule::operator = (DxvkShaderModule&& other) {
    this->m_vkd   = std::move(other.m_vkd);
    this->m_stage = other.m_stage;
    other.m_stage = VkPipelineShaderStageCreateInfo();
    return *this;
  }


  DxvkShader::DxvkShader(
          VkShaderStageFlagBits   stage,
          uint32_t                slotCount,
    const DxvkResourceSlot*       slotInfos,
    const DxvkInterfaceSlots&     iface,
          SpirvCodeBuffer         code,
    const DxvkShaderOptions&      options,
          DxvkShaderConstData&&   constData)
  : m_stage(stage), m_code(code), m_interface(iface),
    m_options(options), m_constData(std::move(constData)) {
    // Write back resource slot infos
    for (uint32_t i = 0; i < slotCount; i++)
      m_slots.push_back(slotInfos[i]);
    
    // Gather the offsets where the binding IDs
    // are stored so we can quickly remap them.
    uint32_t o1VarId = 0;
    
    for (auto ins : code) {
      if (ins.opCode() == spv::OpDecorate) {
        if (ins.arg(2) == spv::DecorationBinding
         || ins.arg(2) == spv::DecorationSpecId)
          m_idOffsets.push_back(ins.offset() + 3);
        
        if (ins.arg(2) == spv::DecorationLocation && ins.arg(3) == 1) {
          m_o1LocOffset = ins.offset() + 3;
          o1VarId = ins.arg(1);
        }
        
        if (ins.arg(2) == spv::DecorationIndex && ins.arg(1) == o1VarId)
          m_o1IdxOffset = ins.offset() + 3;
      }

      if (ins.opCode() == spv::OpExecutionMode) {
        if (ins.arg(2) == spv::ExecutionModeStencilRefReplacingEXT)
          m_flags.set(DxvkShaderFlag::ExportsStencilRef);

        if (ins.arg(2) == spv::ExecutionModeXfb)
          m_flags.set(DxvkShaderFlag::HasTransformFeedback);
      }

      if (ins.opCode() == spv::OpCapability) {
        if (ins.arg(1) == spv::CapabilitySampleRateShading)
          m_flags.set(DxvkShaderFlag::HasSampleRateShading);

        if (ins.arg(1) == spv::CapabilityShaderViewportIndexLayerEXT)
          m_flags.set(DxvkShaderFlag::ExportsViewportIndexLayerFromVertexStage);
      }
    }
  }
  
  
  DxvkShader::~DxvkShader() {
    
  }
  
  
  void DxvkShader::defineResourceSlots(
          DxvkDescriptorSlotMapping& mapping) const {
    for (const auto& slot : m_slots)
      mapping.defineSlot(m_stage, slot);
    
    if (m_interface.pushConstSize) {
      mapping.definePushConstRange(m_stage,
        m_interface.pushConstOffset,
        m_interface.pushConstSize);
    }
  }
  
  
  DxvkShaderModule DxvkShader::createShaderModule(
    const Rc<vk::DeviceFn>&          vkd,
    const DxvkDescriptorSlotMapping& mapping,
    const DxvkShaderModuleCreateInfo& info) {
    SpirvCodeBuffer spirvCode = m_code.decompress();
    uint32_t* code = spirvCode.data();
    
    // Remap resource binding IDs
    for (uint32_t ofs : m_idOffsets) {
      if (code[ofs] < MaxNumResourceSlots)
        code[ofs] = mapping.getBindingId(code[ofs]);
    }

    // For dual-source blending we need to re-map
    // location 1, index 0 to location 0, index 1
    if (info.fsDualSrcBlend && m_o1IdxOffset && m_o1LocOffset)
      std::swap(code[m_o1IdxOffset], code[m_o1LocOffset]);
    
    // Replace undefined input variables with zero
    for (uint32_t u : bit::BitMask(info.undefinedInputs))
      eliminateInput(spirvCode, u);

    // Demote unused output variables (unbound MRTs / unconsumed VS varyings)
    // to private storage so the GPU compiler dead-code-eliminates them.
    for (uint32_t u : bit::BitMask(info.unusedOutputs))
      eliminateOutput(spirvCode, u);

    if (info.outLiveInputs != nullptr)
      *info.outLiveInputs = m_interface.inputSlots & ~info.undefinedInputs;

    // Specialize pipeline spec constants, collapse dead sampler/alpha/point
    // branches into straight-line basic blocks, eliminate dead private stores
    // (such as unbound MRT outputs), deduplicate read-only UBO/input loads,
    // and prune unreferenced VS/FS input variables.
    if (info.specInfo != nullptr)
      optimizeSpecializedSpirv(spirvCode, info.specInfo, m_stage, info.outLiveInputs);

    return DxvkShaderModule(vkd, this, spirvCode);
  }
  
  
  void DxvkShader::dump(std::ostream& outputStream) const {
    m_code.decompress().store(outputStream);
  }


  void DxvkShader::eliminateInput(SpirvCodeBuffer& code, uint32_t location) {
    struct SpirvTypeInfo {
      spv::Op           op            = spv::OpNop;
      uint32_t          baseTypeId    = 0;
      uint32_t          compositeSize = 0;
      spv::StorageClass storageClass  = spv::StorageClassMax;
    };

    std::unordered_map<uint32_t, SpirvTypeInfo> types;
    std::unordered_map<uint32_t, uint32_t>      constants;
    std::unordered_set<uint32_t>                candidates;

    // Find the input variable in question
    size_t   inputVarOffset = 0;
    uint32_t inputVarTypeId = 0;
    uint32_t inputVarId     = 0;

    for (auto ins : code) {
      if (ins.opCode() == spv::OpDecorate) {
        if (ins.arg(2) == spv::DecorationLocation
         && ins.arg(3) == location)
          candidates.insert(ins.arg(1));
      }

      if (ins.opCode() == spv::OpConstant)
        constants.insert({ ins.arg(2), ins.arg(3) });

      if (ins.opCode() == spv::OpTypeFloat || ins.opCode() == spv::OpTypeInt)
        types.insert({ ins.arg(1), { ins.opCode(), 0, ins.arg(2), spv::StorageClassMax }});

      if (ins.opCode() == spv::OpTypeVector)
        types.insert({ ins.arg(1), { ins.opCode(), ins.arg(2), ins.arg(3), spv::StorageClassMax }});

      if (ins.opCode() == spv::OpTypeArray) {
        auto constant = constants.find(ins.arg(3));
        if (constant == constants.end())
          continue;
        types.insert({ ins.arg(1), { ins.opCode(), ins.arg(2), constant->second, spv::StorageClassMax }});
      }

      if (ins.opCode() == spv::OpTypePointer)
        types.insert({ ins.arg(1), { ins.opCode(), ins.arg(3), 0, spv::StorageClass(ins.arg(2)) }});

      if (ins.opCode() == spv::OpVariable && spv::StorageClass(ins.arg(3)) == spv::StorageClassInput) {
        if (candidates.find(ins.arg(2)) != candidates.end()) {
          inputVarOffset = ins.offset();
          inputVarTypeId = ins.arg(1);
          inputVarId     = ins.arg(2);
          break;
        }
      }
    }

    if (!inputVarId)
      return;

    // Declare private pointer types
    auto pointerType = types.find(inputVarTypeId);
    if (pointerType == types.end())
      return;

    code.beginInsertion(inputVarOffset);
    std::vector<std::pair<uint32_t, SpirvTypeInfo>> privateTypes;

    for (auto p  = types.find(pointerType->second.baseTypeId);
              p != types.end();
              p  = types.find(p->second.baseTypeId)) {
      std::pair<uint32_t, SpirvTypeInfo> info = *p;
      info.first = 0;
      info.second.baseTypeId = p->first;
      info.second.storageClass = spv::StorageClassPrivate;

      for (auto t : types) {
        if (t.second.op           == info.second.op
         && t.second.baseTypeId   == info.second.baseTypeId
         && t.second.storageClass == info.second.storageClass)
          info.first = t.first;
      }

      if (!info.first) {
        info.first = code.allocId();

        code.putIns(spv::OpTypePointer, 4);
        code.putWord(info.first);
        code.putWord(info.second.storageClass);
        code.putWord(info.second.baseTypeId);
      }

      privateTypes.push_back(info);
    }

    // Define zero constants
    uint32_t constantId = 0;

    for (auto i = privateTypes.rbegin(); i != privateTypes.rend(); i++) {
      if (constantId) {
        uint32_t compositeSize = i->second.compositeSize;
        uint32_t compositeId   = code.allocId();

        code.putIns(spv::OpConstantComposite, 3 + compositeSize);
        code.putWord(i->second.baseTypeId);
        code.putWord(compositeId);

        for (uint32_t i = 0; i < compositeSize; i++)
          code.putWord(constantId);

        constantId = compositeId;
      } else {
        constantId = code.allocId();

        code.putIns(spv::OpConstant, 4);
        code.putWord(i->second.baseTypeId);
        code.putWord(constantId);
        code.putWord(0);
      }
    }

    // Erase and re-declare variable
    code.erase(4);

    code.putIns(spv::OpVariable, 5);
    code.putWord(privateTypes[0].first);
    code.putWord(inputVarId);
    code.putWord(spv::StorageClassPrivate);
    code.putWord(constantId);

    code.endInsertion();

    // Remove variable from interface list
    for (auto ins : code) {
      if (ins.opCode() == spv::OpEntryPoint) {
        uint32_t argIdx = 2 + code.strLen(ins.chr(2));

        while (argIdx < ins.length()) {
          if (ins.arg(argIdx) == inputVarId) {
            ins.setArg(0, spv::OpEntryPoint | ((ins.length() - 1) << spv::WordCountShift));

            code.beginInsertion(ins.offset() + argIdx);
            code.erase(1);
            code.endInsertion();
            break;
          }

          argIdx += 1;
        }
      }
    }

    // Remove location declarations
    for (auto ins : code) {
      if (ins.opCode() == spv::OpDecorate
       && ins.arg(2) == spv::DecorationLocation
       && ins.arg(1) == inputVarId) {
        code.beginInsertion(ins.offset());
        code.erase(4);
        code.endInsertion();
        break;
      }
    }

    // Fix up pointer types used in access chain instructions
    std::unordered_map<uint32_t, uint32_t> accessChainIds;

    for (auto ins : code) {
      if (ins.opCode() == spv::OpAccessChain
       || ins.opCode() == spv::OpInBoundsAccessChain) {
        uint32_t depth = ins.length() - 4;

        if (ins.arg(3) == inputVarId) {
          // Access chains accessing the variable directly
          ins.setArg(1, privateTypes.at(depth).first);
          accessChainIds.insert({ ins.arg(2), depth });
        } else {
          // Access chains derived from the variable
          auto entry = accessChainIds.find(ins.arg(2));
          if (entry != accessChainIds.end()) {
            depth += entry->second;
            ins.setArg(1, privateTypes.at(depth).first);
            accessChainIds.insert({ ins.arg(2), depth });
          }
        }
      }
    }
  }


  void DxvkShader::eliminateOutput(SpirvCodeBuffer& code, uint32_t location) {
    struct SpirvTypeInfo {
      spv::Op           op            = spv::OpNop;
      uint32_t          baseTypeId    = 0;
      uint32_t          compositeSize = 0;
      spv::StorageClass storageClass  = spv::StorageClassMax;
    };

    std::unordered_map<uint32_t, SpirvTypeInfo> types;
    std::unordered_map<uint32_t, uint32_t>      constants;
    std::unordered_set<uint32_t>                candidates;
    std::unordered_set<uint32_t>                builtIns;

    size_t   outputVarOffset = 0;
    size_t   outputVarLen    = 0;
    uint32_t outputVarTypeId = 0;
    uint32_t outputVarId     = 0;
    uint32_t outputVarInitId = 0;

    for (auto ins : code) {
      if (ins.opCode() == spv::OpDecorate) {
        if (ins.arg(2) == spv::DecorationLocation && ins.arg(3) == location)
          candidates.insert(ins.arg(1));
        else if (ins.arg(2) == spv::DecorationBuiltIn)
          builtIns.insert(ins.arg(1));
      }

      if (ins.opCode() == spv::OpConstant)
        constants.insert({ ins.arg(2), ins.arg(3) });

      if (ins.opCode() == spv::OpTypeFloat || ins.opCode() == spv::OpTypeInt)
        types.insert({ ins.arg(1), { ins.opCode(), 0, ins.arg(2), spv::StorageClassMax }});

      if (ins.opCode() == spv::OpTypeVector)
        types.insert({ ins.arg(1), { ins.opCode(), ins.arg(2), ins.arg(3), spv::StorageClassMax }});

      if (ins.opCode() == spv::OpTypeArray) {
        auto constant = constants.find(ins.arg(3));
        if (constant == constants.end())
          continue;
        types.insert({ ins.arg(1), { ins.opCode(), ins.arg(2), constant->second, spv::StorageClassMax }});
      }

      if (ins.opCode() == spv::OpTypePointer)
        types.insert({ ins.arg(1), { ins.opCode(), ins.arg(3), 0, spv::StorageClass(ins.arg(2)) }});

      if (ins.opCode() == spv::OpVariable && spv::StorageClass(ins.arg(3)) == spv::StorageClassOutput) {
        if (candidates.find(ins.arg(2)) != candidates.end()
         && builtIns.find(ins.arg(2)) == builtIns.end()) {
          outputVarOffset = ins.offset();
          outputVarLen    = ins.length();
          outputVarTypeId = ins.arg(1);
          outputVarId     = ins.arg(2);
          outputVarInitId = ins.length() >= 5 ? ins.arg(4) : 0;
          break;
        }
      }
    }

    if (!outputVarId)
      return;

    auto pointerType = types.find(outputVarTypeId);
    if (pointerType == types.end())
      return;

    code.beginInsertion(outputVarOffset);
    std::vector<std::pair<uint32_t, SpirvTypeInfo>> privateTypes;

    for (auto p  = types.find(pointerType->second.baseTypeId);
              p != types.end();
              p  = types.find(p->second.baseTypeId)) {
      std::pair<uint32_t, SpirvTypeInfo> info = *p;
      info.first = 0;
      info.second.baseTypeId   = p->first;
      info.second.storageClass = spv::StorageClassPrivate;

      for (const auto& t : types) {
        if (t.second.op           == spv::OpTypePointer
         && t.second.baseTypeId   == info.second.baseTypeId
         && t.second.storageClass == info.second.storageClass)
          info.first = t.first;
      }

      if (!info.first) {
        info.first = code.allocId();

        code.putIns(spv::OpTypePointer, 4);
        code.putWord(info.first);
        code.putWord(info.second.storageClass);
        code.putWord(info.second.baseTypeId);
      }

      privateTypes.push_back(info);
    }

    if (privateTypes.empty()) {
      code.endInsertion();
      return;
    }

    uint32_t constantId = outputVarInitId;
    if (!constantId) {
      for (auto i = privateTypes.rbegin(); i != privateTypes.rend(); i++) {
        if (constantId) {
          uint32_t compositeSize = i->second.compositeSize;
          uint32_t compositeId   = code.allocId();

          code.putIns(spv::OpConstantComposite, 3 + compositeSize);
          code.putWord(i->second.baseTypeId);
          code.putWord(compositeId);

          for (uint32_t c = 0; c < compositeSize; c++)
            code.putWord(constantId);

          constantId = compositeId;
        } else {
          constantId = code.allocId();

          code.putIns(spv::OpConstant, 4);
          code.putWord(i->second.baseTypeId);
          code.putWord(constantId);
          code.putWord(0);
        }
      }
    }

    code.erase(outputVarLen);

    code.putIns(spv::OpVariable, 5);
    code.putWord(privateTypes[0].first);
    code.putWord(outputVarId);
    code.putWord(spv::StorageClassPrivate);
    code.putWord(constantId);

    code.endInsertion();

    // Remove variable from OpEntryPoint interface list
    for (auto ins : code) {
      if (ins.opCode() == spv::OpEntryPoint) {
        uint32_t argIdx = 2 + code.strLen(ins.chr(2));

        while (argIdx < ins.length()) {
          if (ins.arg(argIdx) == outputVarId) {
            ins.setArg(0, spv::OpEntryPoint | ((ins.length() - 1) << spv::WordCountShift));

            code.beginInsertion(ins.offset() + argIdx);
            code.erase(1);
            code.endInsertion();
            break;
          }

          argIdx += 1;
        }
      }
    }

    // Remove output-only decorations (Location, Index, interpolation qualifiers, etc.)
    std::vector<std::pair<size_t, size_t>> decsToErase;
    for (auto ins : code) {
      if (ins.opCode() == spv::OpDecorate && ins.arg(1) == outputVarId) {
        spv::Decoration dec = spv::Decoration(ins.arg(2));
        if (dec == spv::DecorationLocation
         || dec == spv::DecorationIndex
         || dec == spv::DecorationComponent
         || dec == spv::DecorationFlat
         || dec == spv::DecorationNoPerspective
         || dec == spv::DecorationCentroid
         || dec == spv::DecorationSample
         || dec == spv::DecorationInvariant
         || dec == spv::DecorationPatch
         || dec == spv::DecorationXfbBuffer
         || dec == spv::DecorationXfbStride
         || dec == spv::DecorationStream) {
          decsToErase.push_back({ ins.offset(), ins.length() });
        }
      }
    }
    for (auto it = decsToErase.rbegin(); it != decsToErase.rend(); ++it) {
      code.beginInsertion(it->first);
      code.erase(it->second);
      code.endInsertion();
    }

    // Fix up pointer types used in access chain instructions
    std::unordered_map<uint32_t, uint32_t> accessChainIds;

    for (auto ins : code) {
      if (ins.opCode() == spv::OpAccessChain
       || ins.opCode() == spv::OpInBoundsAccessChain) {
        uint32_t depth = ins.length() - 4;

        if (ins.arg(3) == outputVarId) {
          ins.setArg(1, privateTypes.at(depth).first);
          accessChainIds.insert({ ins.arg(2), depth });
        } else {
          auto entry = accessChainIds.find(ins.arg(3));
          if (entry != accessChainIds.end()) {
            depth += entry->second;
            ins.setArg(1, privateTypes.at(depth).first);
            accessChainIds.insert({ ins.arg(2), depth });
          }
        }
      }
    }
  }


  void DxvkShader::optimizeSpecializedSpirv(
          SpirvCodeBuffer&      code,
    const VkSpecializationInfo* specInfo,
          VkShaderStageFlagBits stage,
          uint32_t*             outLiveInputs) {
    if (specInfo == nullptr || code.dwords() < 5)
      return;

    const uint32_t* raw = code.data();
    const uint32_t  numWords = code.dwords();
    uint32_t header[5];
    std::memcpy(header, raw, sizeof(header));

    // Parse module into an instruction list.
    struct Ins {
      std::vector<uint32_t> w;
      spv::Op op() const { return spv::Op(w[0] & spv::OpCodeMask); }
      uint32_t len() const { return uint32_t(w.size()); }
      void setOp(spv::Op o) { w[0] = (uint32_t(w.size()) << spv::WordCountShift) | uint32_t(o); }
      void syncLen() { w[0] = (uint32_t(w.size()) << spv::WordCountShift) | (w[0] & spv::OpCodeMask); }
    };

    std::vector<Ins> insts;
    insts.reserve(numWords / 3 + 16);
    uint32_t pos = 5;
    while (pos < numWords) {
      uint32_t wc = raw[pos] >> spv::WordCountShift;
      if (wc == 0 || pos + wc > numWords)
        return;
      Ins ins;
      ins.w.assign(raw + pos, raw + pos + wc);
      insts.push_back(std::move(ins));
      pos += wc;
    }

    // Build SpecId -> uint32 value override map from VkSpecializationInfo.
    std::unordered_map<uint32_t, uint32_t> specOverride;
    if (specInfo->pMapEntries != nullptr && specInfo->pData != nullptr) {
      const uint8_t* bytes = static_cast<const uint8_t*>(specInfo->pData);
      for (uint32_t i = 0; i < specInfo->mapEntryCount; i++) {
        const auto& e = specInfo->pMapEntries[i];
        if (e.size == sizeof(uint32_t) && e.offset + sizeof(uint32_t) <= specInfo->dataSize) {
          uint32_t val = 0;
          std::memcpy(&val, bytes + e.offset, sizeof(uint32_t));
          specOverride[e.constantID] = val;
        }
      }
    }

    // Collect SpecId / Location / BuiltIn decorations and find where functions start.
    std::unordered_map<uint32_t, uint32_t> idToSpecId;
    std::unordered_map<uint32_t, uint32_t> locOfVar;
    std::unordered_set<uint32_t> hasBuiltInVar;
    size_t firstFuncIdx = insts.size();
    for (size_t i = 0; i < insts.size(); i++) {
      const auto& ins = insts[i];
      if (ins.op() == spv::OpDecorate && ins.len() >= 3) {
        if (ins.w[2] == spv::DecorationSpecId && ins.len() >= 4)
          idToSpecId[ins.w[1]] = ins.w[3];
        else if (ins.w[2] == spv::DecorationLocation && ins.len() >= 4)
          locOfVar[ins.w[1]] = ins.w[3];
        else if (ins.w[2] == spv::DecorationBuiltIn)
          hasBuiltInVar.insert(ins.w[1]);
      } else if (ins.op() == spv::OpFunction && firstFuncIdx == insts.size()) {
        firstFuncIdx = i;
      }
    }

    // Track types, constants, and global variable storage classes.
    std::unordered_set<uint32_t> typeIsBool;
    std::unordered_set<uint32_t> typeIsInt32;
    std::unordered_set<uint32_t> simpleScalarVecTypes;
    std::unordered_set<uint32_t> simpleInputPtrTypes;
    std::unordered_map<uint32_t, uint32_t> constScalar;
    std::unordered_set<uint32_t> constIsBool;
    std::unordered_map<uint32_t, std::vector<uint8_t>> constBoolVec;
    std::unordered_set<uint32_t> foldedSpecIds;
    std::unordered_set<uint32_t> unfoldedSpecIds;
    std::unordered_map<uint32_t, spv::StorageClass> globalVarClass;
    std::unordered_set<uint32_t> entryPointIds;

    auto evalIntBoolOp = [&](spv::Op subOp, const uint32_t* ops, uint32_t nOps,
                             bool& outIsBool, uint32_t& outVal) -> bool {
      auto getC = [&](uint32_t id, uint32_t& v) -> bool {
        auto it = constScalar.find(id);
        if (it == constScalar.end()) return false;
        v = it->second;
        return true;
      };
      uint32_t a = 0, b = 0, c = 0;
      switch (subOp) {
        case spv::OpLogicalNot:
          if (nOps != 1 || !getC(ops[0], a)) return false;
          outIsBool = true; outVal = (a == 0u) ? 1u : 0u; return true;
        case spv::OpLogicalAnd:
          if (nOps != 2 || !getC(ops[0], a) || !getC(ops[1], b)) return false;
          outIsBool = true; outVal = ((a != 0u) && (b != 0u)) ? 1u : 0u; return true;
        case spv::OpLogicalOr:
          if (nOps != 2 || !getC(ops[0], a) || !getC(ops[1], b)) return false;
          outIsBool = true; outVal = ((a != 0u) || (b != 0u)) ? 1u : 0u; return true;
        case spv::OpLogicalEqual:
          if (nOps != 2 || !getC(ops[0], a) || !getC(ops[1], b)) return false;
          outIsBool = true; outVal = ((a != 0u) == (b != 0u)) ? 1u : 0u; return true;
        case spv::OpLogicalNotEqual:
          if (nOps != 2 || !getC(ops[0], a) || !getC(ops[1], b)) return false;
          outIsBool = true; outVal = ((a != 0u) != (b != 0u)) ? 1u : 0u; return true;
        case spv::OpIEqual:
          if (nOps != 2 || !getC(ops[0], a) || !getC(ops[1], b)) return false;
          outIsBool = true; outVal = (a == b) ? 1u : 0u; return true;
        case spv::OpINotEqual:
          if (nOps != 2 || !getC(ops[0], a) || !getC(ops[1], b)) return false;
          outIsBool = true; outVal = (a != b) ? 1u : 0u; return true;
        case spv::OpULessThan:
          if (nOps != 2 || !getC(ops[0], a) || !getC(ops[1], b)) return false;
          outIsBool = true; outVal = (a < b) ? 1u : 0u; return true;
        case spv::OpUGreaterThan:
          if (nOps != 2 || !getC(ops[0], a) || !getC(ops[1], b)) return false;
          outIsBool = true; outVal = (a > b) ? 1u : 0u; return true;
        case spv::OpULessThanEqual:
          if (nOps != 2 || !getC(ops[0], a) || !getC(ops[1], b)) return false;
          outIsBool = true; outVal = (a <= b) ? 1u : 0u; return true;
        case spv::OpUGreaterThanEqual:
          if (nOps != 2 || !getC(ops[0], a) || !getC(ops[1], b)) return false;
          outIsBool = true; outVal = (a >= b) ? 1u : 0u; return true;
        case spv::OpSLessThan:
          if (nOps != 2 || !getC(ops[0], a) || !getC(ops[1], b)) return false;
          outIsBool = true; outVal = (int32_t(a) < int32_t(b)) ? 1u : 0u; return true;
        case spv::OpSGreaterThan:
          if (nOps != 2 || !getC(ops[0], a) || !getC(ops[1], b)) return false;
          outIsBool = true; outVal = (int32_t(a) > int32_t(b)) ? 1u : 0u; return true;
        case spv::OpSLessThanEqual:
          if (nOps != 2 || !getC(ops[0], a) || !getC(ops[1], b)) return false;
          outIsBool = true; outVal = (int32_t(a) <= int32_t(b)) ? 1u : 0u; return true;
        case spv::OpSGreaterThanEqual:
          if (nOps != 2 || !getC(ops[0], a) || !getC(ops[1], b)) return false;
          outIsBool = true; outVal = (int32_t(a) >= int32_t(b)) ? 1u : 0u; return true;
        case spv::OpBitwiseAnd:
          if (nOps != 2 || !getC(ops[0], a) || !getC(ops[1], b)) return false;
          outIsBool = false; outVal = a & b; return true;
        case spv::OpBitwiseOr:
          if (nOps != 2 || !getC(ops[0], a) || !getC(ops[1], b)) return false;
          outIsBool = false; outVal = a | b; return true;
        case spv::OpBitwiseXor:
          if (nOps != 2 || !getC(ops[0], a) || !getC(ops[1], b)) return false;
          outIsBool = false; outVal = a ^ b; return true;
        case spv::OpNot:
          if (nOps != 1 || !getC(ops[0], a)) return false;
          outIsBool = false; outVal = ~a; return true;
        case spv::OpShiftRightLogical:
          if (nOps != 2 || !getC(ops[0], a) || !getC(ops[1], b) || b >= 32u) return false;
          outIsBool = false; outVal = a >> b; return true;
        case spv::OpShiftLeftLogical:
          if (nOps != 2 || !getC(ops[0], a) || !getC(ops[1], b) || b >= 32u) return false;
          outIsBool = false; outVal = a << b; return true;
        case spv::OpIAdd:
          if (nOps != 2 || !getC(ops[0], a) || !getC(ops[1], b)) return false;
          outIsBool = false; outVal = a + b; return true;
        case spv::OpISub:
          if (nOps != 2 || !getC(ops[0], a) || !getC(ops[1], b)) return false;
          outIsBool = false; outVal = a - b; return true;
        case spv::OpIMul:
          if (nOps != 2 || !getC(ops[0], a) || !getC(ops[1], b)) return false;
          outIsBool = false; outVal = a * b; return true;
        case spv::OpBitFieldUExtract:
          if (nOps != 3 || !getC(ops[0], a) || !getC(ops[1], b) || !getC(ops[2], c)) return false;
          if (b + c > 32u) return false;
          outIsBool = false;
          outVal = (c == 0u) ? 0u : ((c == 32u) ? a : ((a >> b) & ((1u << c) - 1u)));
          return true;
        case spv::OpSelect:
          if (nOps != 3 || !getC(ops[0], a) || !getC(ops[1], b) || !getC(ops[2], c)) return false;
          outIsBool = constIsBool.count(ops[1]) != 0;
          outVal = (a != 0u) ? b : c;
          return true;
        default:
          return false;
      }
    };

    // Pass 1: Specialize global OpSpecConstant* into concrete OpConstant*.
    for (size_t i = 0; i < firstFuncIdx; i++) {
      auto& ins = insts[i];
      spv::Op op = ins.op();
      if (op == spv::OpEntryPoint) {
        // ExecutionModel(1), EntryPoint(2), Name(3..), InterfaceIds...
        uint32_t idx = 3;
        while (idx < ins.len()) {
          uint32_t w = ins.w[idx++];
          if ((w & 0xFFu) == 0 || ((w >> 8) & 0xFFu) == 0 || ((w >> 16) & 0xFFu) == 0 || ((w >> 24) & 0xFFu) == 0)
            break;
        }
        for (; idx < ins.len(); idx++)
          entryPointIds.insert(ins.w[idx]);
      } else if (op == spv::OpTypeBool) {
        typeIsBool.insert(ins.w[1]);
        simpleScalarVecTypes.insert(ins.w[1]);
      } else if (op == spv::OpTypeInt && ins.len() >= 4) {
        if (ins.w[2] == 32u)
          typeIsInt32.insert(ins.w[1]);
        simpleScalarVecTypes.insert(ins.w[1]);
      } else if (op == spv::OpTypeFloat && ins.len() == 3) {
        simpleScalarVecTypes.insert(ins.w[1]);
      } else if (op == spv::OpTypeVector && ins.len() == 4
              && simpleScalarVecTypes.count(ins.w[2])) {
        simpleScalarVecTypes.insert(ins.w[1]);
      } else if (op == spv::OpTypePointer && ins.len() == 4
              && ins.w[2] == uint32_t(spv::StorageClassInput)
              && simpleScalarVecTypes.count(ins.w[3])) {
        simpleInputPtrTypes.insert(ins.w[1]);
      } else if (op == spv::OpConstant && ins.len() == 4) {
        constScalar[ins.w[2]] = ins.w[3];
      } else if (op == spv::OpConstantTrue && ins.len() == 3) {
        constScalar[ins.w[2]] = 1u;
        constIsBool.insert(ins.w[2]);
      } else if (op == spv::OpConstantFalse && ins.len() == 3) {
        constScalar[ins.w[2]] = 0u;
        constIsBool.insert(ins.w[2]);
      } else if (op == spv::OpConstantComposite && ins.len() >= 4) {
        bool allBool = true;
        std::vector<uint8_t> bv;
        bv.reserve(ins.len() - 3);
        for (uint32_t k = 3; k < ins.len(); k++) {
          if (!constIsBool.count(ins.w[k])) { allBool = false; break; }
          bv.push_back(uint8_t(constScalar[ins.w[k]] != 0u));
        }
        if (allBool)
          constBoolVec[ins.w[2]] = std::move(bv);
      } else if (op == spv::OpSpecConstant && ins.len() == 4) {
        uint32_t id = ins.w[2];
        uint32_t val = ins.w[3];
        auto sid = idToSpecId.find(id);
        if (sid != idToSpecId.end()) {
          auto ov = specOverride.find(sid->second);
          if (ov != specOverride.end())
            val = ov->second;
        }
        ins.w[3] = val;
        ins.setOp(spv::OpConstant);
        constScalar[id] = val;
        foldedSpecIds.insert(id);
      } else if (op == spv::OpSpecConstantTrue || op == spv::OpSpecConstantFalse) {
        uint32_t id = ins.w[2];
        uint32_t val = (op == spv::OpSpecConstantTrue) ? 1u : 0u;
        auto sid = idToSpecId.find(id);
        if (sid != idToSpecId.end()) {
          auto ov = specOverride.find(sid->second);
          if (ov != specOverride.end())
            val = (ov->second != 0u) ? 1u : 0u;
        }
        ins.setOp(val ? spv::OpConstantTrue : spv::OpConstantFalse);
        constScalar[id] = val;
        constIsBool.insert(id);
        foldedSpecIds.insert(id);
      } else if (op == spv::OpSpecConstantOp && ins.len() >= 5) {
        uint32_t ty = ins.w[1];
        uint32_t id = ins.w[2];
        spv::Op subOp = spv::Op(ins.w[3]);
        bool outBool = false;
        uint32_t outVal = 0;
        if (evalIntBoolOp(subOp, ins.w.data() + 4, ins.len() - 4, outBool, outVal)
         && ((outBool && typeIsBool.count(ty)) || (!outBool && typeIsInt32.count(ty)))) {
          if (outBool) {
            ins.w = { 0u, ty, id };
            ins.setOp(outVal ? spv::OpConstantTrue : spv::OpConstantFalse);
            constScalar[id] = outVal;
            constIsBool.insert(id);
          } else {
            ins.w = { 0u, ty, id, outVal };
            ins.setOp(spv::OpConstant);
            constScalar[id] = outVal;
          }
          foldedSpecIds.insert(id);
        } else {
          unfoldedSpecIds.insert(id);
        }
      } else if (op == spv::OpSpecConstantComposite && ins.len() >= 4) {
        uint32_t id = ins.w[2];
        bool hasUnfolded = false;
        for (uint32_t k = 3; k < ins.len(); k++) {
          if (unfoldedSpecIds.count(ins.w[k])) { hasUnfolded = true; break; }
        }
        if (!hasUnfolded) {
          ins.setOp(spv::OpConstantComposite);
          foldedSpecIds.insert(id);
          bool allBool = true;
          std::vector<uint8_t> bv;
          bv.reserve(ins.len() - 3);
          for (uint32_t k = 3; k < ins.len(); k++) {
            if (!constIsBool.count(ins.w[k])) { allBool = false; break; }
            bv.push_back(uint8_t(constScalar[ins.w[k]] != 0u));
          }
          if (allBool)
            constBoolVec[id] = std::move(bv);
        } else {
          unfoldedSpecIds.insert(id);
        }
      } else if (op == spv::OpSpecConstant) {
        unfoldedSpecIds.insert(ins.w[2]);
      } else if (op == spv::OpVariable && ins.len() >= 4) {
        globalVarClass[ins.w[2]] = spv::StorageClass(ins.w[3]);
      }
    }

    // Helper: visit every value-operand ID slot inside a function-body instruction.
    // Returns false if the opcode is unrecognized (safety abort).
    auto visitBodyValueOperands = [](Ins& ins, auto&& fn) -> bool {
      spv::Op op = ins.op();
      uint32_t len = ins.len();
      switch (op) {
        case spv::OpNop:
        case spv::OpLabel:
        case spv::OpFunction:
        case spv::OpFunctionParameter:
        case spv::OpFunctionEnd:
        case spv::OpBranch:
        case spv::OpSelectionMerge:
        case spv::OpLoopMerge:
        case spv::OpReturn:
        case spv::OpKill:
        case spv::OpDemoteToHelperInvocationEXT:
        case spv::OpUnreachable:
        case spv::OpEmitVertex:
        case spv::OpEndPrimitive:
        case spv::OpUndef:
          return true;
        case spv::OpVariable:
          if (len >= 5) fn(ins.w[4]);
          return true;
        case spv::OpReturnValue:
        case spv::OpBranchConditional:
        case spv::OpSwitch:
        case spv::OpEmitStreamVertex:
        case spv::OpEndStreamPrimitive:
          if (len >= 2) fn(ins.w[1]);
          return true;
        case spv::OpPhi:
          for (uint32_t k = 3; k + 1 < len; k += 2)
            fn(ins.w[k]);
          return true;
        case spv::OpLoad:
        case spv::OpArrayLength:
        case spv::OpCompositeExtract:
          if (len >= 4) fn(ins.w[3]);
          return true;
        case spv::OpStore:
          if (len >= 3) { fn(ins.w[1]); fn(ins.w[2]); }
          return true;
        case spv::OpVectorShuffle:
        case spv::OpCompositeInsert:
          if (len >= 5) { fn(ins.w[3]); fn(ins.w[4]); }
          return true;
        case spv::OpExtInst:
          for (uint32_t k = 5; k < len; k++) fn(ins.w[k]);
          return true;
        case spv::OpImageSampleImplicitLod:
        case spv::OpImageSampleExplicitLod:
        case spv::OpImageSampleProjImplicitLod:
        case spv::OpImageSampleProjExplicitLod:
        case spv::OpImageFetch:
        case spv::OpImageRead:
          if (len >= 5) { fn(ins.w[3]); fn(ins.w[4]); }
          for (uint32_t k = 6; k < len; k++) fn(ins.w[k]); // w[5] is ImageOperands mask
          return true;
        case spv::OpImageSampleDrefImplicitLod:
        case spv::OpImageSampleDrefExplicitLod:
        case spv::OpImageSampleProjDrefImplicitLod:
        case spv::OpImageSampleProjDrefExplicitLod:
        case spv::OpImageGather:
        case spv::OpImageDrefGather:
          if (len >= 6) { fn(ins.w[3]); fn(ins.w[4]); fn(ins.w[5]); }
          for (uint32_t k = 7; k < len; k++) fn(ins.w[k]); // w[6] is ImageOperands mask
          return true;
        case spv::OpImageWrite:
          if (len >= 4) { fn(ins.w[1]); fn(ins.w[2]); fn(ins.w[3]); }
          for (uint32_t k = 5; k < len; k++) fn(ins.w[k]); // w[4] is ImageOperands mask
          return true;
        case spv::OpControlBarrier:
        case spv::OpMemoryBarrier:
        case spv::OpAtomicStore:
          for (uint32_t k = 1; k < len; k++) fn(ins.w[k]);
          return true;
        case spv::OpAccessChain:
        case spv::OpInBoundsAccessChain:
        case spv::OpCompositeConstruct:
        case spv::OpCopyObject:
        case spv::OpVectorExtractDynamic:
        case spv::OpTranspose:
        case spv::OpFNegate:
        case spv::OpFAdd:
        case spv::OpFSub:
        case spv::OpFMul:
        case spv::OpFDiv:
        case spv::OpFRem:
        case spv::OpFMod:
        case spv::OpVectorTimesScalar:
        case spv::OpMatrixTimesScalar:
        case spv::OpVectorTimesMatrix:
        case spv::OpMatrixTimesVector:
        case spv::OpMatrixTimesMatrix:
        case spv::OpOuterProduct:
        case spv::OpDot:
        case spv::OpSNegate:
        case spv::OpIAdd:
        case spv::OpISub:
        case spv::OpIMul:
        case spv::OpUDiv:
        case spv::OpSDiv:
        case spv::OpUMod:
        case spv::OpSRem:
        case spv::OpSMod:
        case spv::OpShiftRightLogical:
        case spv::OpShiftRightArithmetic:
        case spv::OpShiftLeftLogical:
        case spv::OpBitwiseOr:
        case spv::OpBitwiseXor:
        case spv::OpBitwiseAnd:
        case spv::OpNot:
        case spv::OpBitFieldInsert:
        case spv::OpBitFieldSExtract:
        case spv::OpBitFieldUExtract:
        case spv::OpBitReverse:
        case spv::OpBitCount:
        case spv::OpConvertFToU:
        case spv::OpConvertFToS:
        case spv::OpConvertSToF:
        case spv::OpConvertUToF:
        case spv::OpFConvert:
        case spv::OpBitcast:
        case spv::OpLogicalEqual:
        case spv::OpLogicalNotEqual:
        case spv::OpLogicalOr:
        case spv::OpLogicalAnd:
        case spv::OpLogicalNot:
        case spv::OpSelect:
        case spv::OpIEqual:
        case spv::OpINotEqual:
        case spv::OpUGreaterThan:
        case spv::OpSGreaterThan:
        case spv::OpUGreaterThanEqual:
        case spv::OpSGreaterThanEqual:
        case spv::OpULessThan:
        case spv::OpSLessThan:
        case spv::OpULessThanEqual:
        case spv::OpSLessThanEqual:
        case spv::OpFOrdEqual:
        case spv::OpFUnordEqual:
        case spv::OpFOrdNotEqual:
        case spv::OpFUnordNotEqual:
        case spv::OpFOrdLessThan:
        case spv::OpFUnordLessThan:
        case spv::OpFOrdGreaterThan:
        case spv::OpFUnordGreaterThan:
        case spv::OpFOrdLessThanEqual:
        case spv::OpFUnordLessThanEqual:
        case spv::OpFOrdGreaterThanEqual:
        case spv::OpFUnordGreaterThanEqual:
        case spv::OpIsNan:
        case spv::OpIsInf:
        case spv::OpAny:
        case spv::OpAll:
        case spv::OpDPdx:
        case spv::OpDPdy:
        case spv::OpFwidth:
        case spv::OpDPdxFine:
        case spv::OpDPdyFine:
        case spv::OpFwidthFine:
        case spv::OpDPdxCoarse:
        case spv::OpDPdyCoarse:
        case spv::OpFwidthCoarse:
        case spv::OpImage:
        case spv::OpSampledImage:
        case spv::OpImageTexelPointer:
        case spv::OpImageQuerySize:
        case spv::OpImageQuerySizeLod:
        case spv::OpImageQueryLod:
        case spv::OpImageQueryLevels:
        case spv::OpImageQuerySamples:
        case spv::OpFunctionCall:
        case spv::OpAtomicLoad:
        case spv::OpAtomicExchange:
        case spv::OpAtomicCompareExchange:
        case spv::OpAtomicIIncrement:
        case spv::OpAtomicIDecrement:
        case spv::OpAtomicIAdd:
        case spv::OpAtomicISub:
        case spv::OpAtomicSMin:
        case spv::OpAtomicUMin:
        case spv::OpAtomicSMax:
        case spv::OpAtomicUMax:
        case spv::OpAtomicAnd:
        case spv::OpAtomicOr:
        case spv::OpAtomicXor:
        case spv::OpGroupNonUniformElect:
        case spv::OpGroupNonUniformBallot:
        case spv::OpGroupNonUniformBallotBitCount:
        case spv::OpGroupNonUniformBroadcastFirst:
          for (uint32_t k = 3; k < len; k++) fn(ins.w[k]);
          return true;
        default:
          return false;
      }
    };

    auto getBodyResultId = [](const Ins& ins) -> uint32_t {
      switch (ins.op()) {
        case spv::OpNop:
        case spv::OpLabel:
        case spv::OpFunction:
        case spv::OpFunctionParameter:
        case spv::OpFunctionEnd:
        case spv::OpStore:
        case spv::OpImageWrite:
        case spv::OpBranch:
        case spv::OpBranchConditional:
        case spv::OpSwitch:
        case spv::OpReturn:
        case spv::OpReturnValue:
        case spv::OpKill:
        case spv::OpDemoteToHelperInvocationEXT:
        case spv::OpUnreachable:
        case spv::OpSelectionMerge:
        case spv::OpLoopMerge:
        case spv::OpEmitVertex:
        case spv::OpEndPrimitive:
        case spv::OpEmitStreamVertex:
        case spv::OpEndStreamPrimitive:
        case spv::OpControlBarrier:
        case spv::OpMemoryBarrier:
        case spv::OpAtomicStore:
          return 0u;
        default:
          return ins.len() >= 3 ? ins.w[2] : 0u;
      }
    };

    auto isPureDceOp = [](const Ins& ins) -> bool {
      spv::Op op = ins.op();
      switch (op) {
        case spv::OpLoad:
          // Only non-volatile loads (len == 4 => no MemoryAccess mask).
          return ins.len() == 4;
        case spv::OpExtInst:
          // GLSL.std.450 Modf (35) and Frexp (51) write through a pointer operand.
          return ins.len() >= 5 && ins.w[4] != 35u && ins.w[4] != 51u;
        case spv::OpAccessChain:
        case spv::OpInBoundsAccessChain:
        case spv::OpVectorShuffle:
        case spv::OpCompositeConstruct:
        case spv::OpCompositeExtract:
        case spv::OpCompositeInsert:
        case spv::OpCopyObject:
        case spv::OpVectorExtractDynamic:
        case spv::OpTranspose:
        case spv::OpFNegate:
        case spv::OpFAdd:
        case spv::OpFSub:
        case spv::OpFMul:
        case spv::OpFDiv:
        case spv::OpFRem:
        case spv::OpFMod:
        case spv::OpVectorTimesScalar:
        case spv::OpMatrixTimesScalar:
        case spv::OpVectorTimesMatrix:
        case spv::OpMatrixTimesVector:
        case spv::OpMatrixTimesMatrix:
        case spv::OpOuterProduct:
        case spv::OpDot:
        case spv::OpSNegate:
        case spv::OpIAdd:
        case spv::OpISub:
        case spv::OpIMul:
        case spv::OpUDiv:
        case spv::OpSDiv:
        case spv::OpUMod:
        case spv::OpSRem:
        case spv::OpSMod:
        case spv::OpShiftRightLogical:
        case spv::OpShiftRightArithmetic:
        case spv::OpShiftLeftLogical:
        case spv::OpBitwiseOr:
        case spv::OpBitwiseXor:
        case spv::OpBitwiseAnd:
        case spv::OpNot:
        case spv::OpBitFieldInsert:
        case spv::OpBitFieldSExtract:
        case spv::OpBitFieldUExtract:
        case spv::OpBitReverse:
        case spv::OpBitCount:
        case spv::OpConvertFToU:
        case spv::OpConvertFToS:
        case spv::OpConvertSToF:
        case spv::OpConvertUToF:
        case spv::OpFConvert:
        case spv::OpBitcast:
        case spv::OpLogicalEqual:
        case spv::OpLogicalNotEqual:
        case spv::OpLogicalOr:
        case spv::OpLogicalAnd:
        case spv::OpLogicalNot:
        case spv::OpSelect:
        case spv::OpIEqual:
        case spv::OpINotEqual:
        case spv::OpUGreaterThan:
        case spv::OpSGreaterThan:
        case spv::OpUGreaterThanEqual:
        case spv::OpSGreaterThanEqual:
        case spv::OpULessThan:
        case spv::OpSLessThan:
        case spv::OpULessThanEqual:
        case spv::OpSLessThanEqual:
        case spv::OpFOrdEqual:
        case spv::OpFUnordEqual:
        case spv::OpFOrdNotEqual:
        case spv::OpFUnordNotEqual:
        case spv::OpFOrdLessThan:
        case spv::OpFUnordLessThan:
        case spv::OpFOrdGreaterThan:
        case spv::OpFUnordGreaterThan:
        case spv::OpFOrdLessThanEqual:
        case spv::OpFUnordLessThanEqual:
        case spv::OpFOrdGreaterThanEqual:
        case spv::OpFUnordGreaterThanEqual:
        case spv::OpIsNan:
        case spv::OpIsInf:
        case spv::OpAny:
        case spv::OpAll:
        case spv::OpDPdx:
        case spv::OpDPdy:
        case spv::OpFwidth:
        case spv::OpDPdxFine:
        case spv::OpDPdyFine:
        case spv::OpFwidthFine:
        case spv::OpDPdxCoarse:
        case spv::OpDPdyCoarse:
        case spv::OpFwidthCoarse:
        case spv::OpImage:
        case spv::OpSampledImage:
        case spv::OpImageQuerySize:
        case spv::OpImageQuerySizeLod:
        case spv::OpImageQueryLevels:
        case spv::OpImageQuerySamples:
        case spv::OpUndef:
          return true;
        default:
          return false;
      }
    };

    // Safety pre-check: ensure all function-body opcodes are known.
    for (size_t i = firstFuncIdx; i < insts.size(); i++) {
      if (!visitBodyValueOperands(insts[i], [](uint32_t&) {}))
        return;
    }

    // Split functions into (header, basic blocks, OpFunctionEnd).
    struct Block {
      uint32_t         labelId = 0;
      std::vector<Ins> body; // starts with OpLabel
    };
    struct Func {
      std::vector<Ins>   header; // OpFunction + OpFunctionParameter*
      std::vector<Block> blocks;
      Ins                endIns; // OpFunctionEnd
    };

    std::vector<Ins>  globalInsts(insts.begin(), insts.begin() + firstFuncIdx);
    std::vector<Func> funcs;
    {
      size_t i = firstFuncIdx;
      while (i < insts.size()) {
        if (insts[i].op() != spv::OpFunction)
          return;
        Func fn;
        fn.header.push_back(std::move(insts[i++]));
        while (i < insts.size() && insts[i].op() == spv::OpFunctionParameter)
          fn.header.push_back(std::move(insts[i++]));
        while (i < insts.size() && insts[i].op() != spv::OpFunctionEnd) {
          if (insts[i].op() != spv::OpLabel)
            return;
          Block blk;
          blk.labelId = insts[i].w[1];
          blk.body.push_back(std::move(insts[i++]));
          while (i < insts.size() && insts[i].op() != spv::OpLabel && insts[i].op() != spv::OpFunctionEnd)
            blk.body.push_back(std::move(insts[i++]));
          fn.blocks.push_back(std::move(blk));
        }
        if (i >= insts.size() || insts[i].op() != spv::OpFunctionEnd)
          return;
        fn.endIns = std::move(insts[i++]);
        funcs.push_back(std::move(fn));
      }
    }

    // Pass 2: Per-function constant propagation, select/branch/switch folding,
    // unreachable block pruning, single-pred OpPhi elimination, and block fusion.
    for (auto& fn : funcs) {
      for (int iter = 0; iter < 5; iter++) {
        bool changed = false;
        std::unordered_map<uint32_t, uint32_t> replaceId;
        auto resolveId = [&](uint32_t id) -> uint32_t {
          for (int d = 0; d < 16; d++) {
            auto it = replaceId.find(id);
            if (it == replaceId.end() || it->second == id) break;
            id = it->second;
          }
          return id;
        };

        // 2a. Local constant folding + OpSelect folding + constant branch/switch folding.
        for (auto& blk : fn.blocks) {
          std::vector<Ins> nextBody;
          nextBody.reserve(blk.body.size());
          for (size_t k = 0; k < blk.body.size(); k++) {
            Ins& ins = blk.body[k];
            visitBodyValueOperands(ins, [&](uint32_t& id) { id = resolveId(id); });
            spv::Op op = ins.op();

            // Constant-evaluate integer/bool ops inside function body.
            if (ins.len() >= 4) {
              uint32_t resId = getBodyResultId(ins);
              if (resId != 0u) {
                bool outBool = false;
                uint32_t outVal = 0;
                if (op == spv::OpCompositeConstruct && ins.len() >= 4) {
                  bool allBool = true;
                  std::vector<uint8_t> bv;
                  bv.reserve(ins.len() - 3);
                  for (uint32_t m = 3; m < ins.len(); m++) {
                    if (!constIsBool.count(ins.w[m])) { allBool = false; break; }
                    bv.push_back(uint8_t(constScalar[ins.w[m]] != 0u));
                  }
                  if (allBool)
                    constBoolVec[resId] = std::move(bv);
                } else if (op != spv::OpSelect
                        && evalIntBoolOp(op, ins.w.data() + 3, ins.len() - 3, outBool, outVal)) {
                  constScalar[resId] = outVal;
                  if (outBool) constIsBool.insert(resId);
                }
              }
            }

            // Fold OpSelect with constant scalar bool or all-true/all-false bool vector.
            if (op == spv::OpSelect && ins.len() == 6) {
              uint32_t condId = ins.w[3];
              uint32_t tVal   = ins.w[4];
              uint32_t fVal   = ins.w[5];
              if (constIsBool.count(condId)) {
                replaceId[ins.w[2]] = (constScalar[condId] != 0u) ? tVal : fVal;
                changed = true;
                continue;
              }
              auto bvit = constBoolVec.find(condId);
              if (bvit != constBoolVec.end() && !bvit->second.empty()) {
                bool allT = true, allF = true;
                for (uint8_t v : bvit->second) {
                  if (v) allF = false; else allT = false;
                }
                if (allT || allF) {
                  replaceId[ins.w[2]] = allT ? tVal : fVal;
                  changed = true;
                  continue;
                }
              }
            }

            // Fold OpBranchConditional on constant bool (never if preceded by OpLoopMerge).
            if (op == spv::OpBranchConditional && ins.len() >= 4 && constIsBool.count(ins.w[1])) {
              bool prevIsLoop = !nextBody.empty() && nextBody.back().op() == spv::OpLoopMerge;
              if (!prevIsLoop) {
                if (!nextBody.empty() && nextBody.back().op() == spv::OpSelectionMerge)
                  nextBody.pop_back();
                uint32_t takenLbl = (constScalar[ins.w[1]] != 0u) ? ins.w[2] : ins.w[3];
                Ins br;
                br.w = { (2u << spv::WordCountShift) | uint32_t(spv::OpBranch), takenLbl };
                nextBody.push_back(std::move(br));
                changed = true;
                continue;
              }
            }

            // Fold OpSwitch on constant selector (never if preceded by OpLoopMerge).
            if (op == spv::OpSwitch && ins.len() >= 3 && constScalar.count(ins.w[1])) {
              bool prevIsLoop = !nextBody.empty() && nextBody.back().op() == spv::OpLoopMerge;
              if (!prevIsLoop) {
                if (!nextBody.empty() && nextBody.back().op() == spv::OpSelectionMerge)
                  nextBody.pop_back();
                uint32_t selVal   = constScalar[ins.w[1]];
                uint32_t takenLbl = ins.w[2];
                for (uint32_t m = 3; m + 1 < ins.len(); m += 2) {
                  if (ins.w[m] == selVal) {
                    takenLbl = ins.w[m + 1];
                    break;
                  }
                }
                Ins br;
                br.w = { (2u << spv::WordCountShift) | uint32_t(spv::OpBranch), takenLbl };
                nextBody.push_back(std::move(br));
                changed = true;
                continue;
              }
            }

            nextBody.push_back(std::move(ins));
          }
          blk.body = std::move(nextBody);
        }

        // Propagate replaceId across all blocks.
        if (!replaceId.empty()) {
          for (auto& blk : fn.blocks)
            for (auto& ins : blk.body)
              visitBodyValueOperands(ins, [&](uint32_t& id) { id = resolveId(id); });
        }

        // 2b. Reachability BFS from entry block 0.
        if (fn.blocks.empty()) break;
        std::unordered_map<uint32_t, size_t> lblToIdx;
        for (size_t b = 0; b < fn.blocks.size(); b++)
          lblToIdx[fn.blocks[b].labelId] = b;

        std::vector<uint8_t> reachable(fn.blocks.size(), 0);
        std::queue<size_t> q;
        reachable[0] = 1;
        q.push(0);
        auto pushLbl = [&](uint32_t lbl) {
          auto it = lblToIdx.find(lbl);
          if (it != lblToIdx.end() && !reachable[it->second]) {
            reachable[it->second] = 1;
            q.push(it->second);
          }
        };
        while (!q.empty()) {
          size_t bi = q.front(); q.pop();
          const auto& body = fn.blocks[bi].body;
          if (body.empty()) continue;
          const auto& term = body.back();
          if (term.op() == spv::OpBranch) {
            pushLbl(term.w[1]);
          } else if (term.op() == spv::OpBranchConditional) {
            pushLbl(term.w[2]);
            pushLbl(term.w[3]);
          } else if (term.op() == spv::OpSwitch) {
            pushLbl(term.w[2]);
            for (uint32_t m = 4; m < term.len(); m += 2)
              pushLbl(term.w[m]);
          }
        }

        std::unordered_set<uint32_t> liveLabels;
        std::vector<Block> liveBlocks;
        liveBlocks.reserve(fn.blocks.size());
        for (size_t b = 0; b < fn.blocks.size(); b++) {
          if (reachable[b]) {
            liveLabels.insert(fn.blocks[b].labelId);
            liveBlocks.push_back(std::move(fn.blocks[b]));
          } else {
            changed = true;
          }
        }
        fn.blocks = std::move(liveBlocks);

        // Build actual predecessor sets for reachable blocks.
        std::unordered_map<uint32_t, std::unordered_set<uint32_t>> preds;
        std::unordered_set<uint32_t> protectedLabels;
        for (const auto& blk : fn.blocks) {
          for (const auto& ins : blk.body) {
            if (ins.op() == spv::OpSelectionMerge) {
              protectedLabels.insert(ins.w[1]);
            } else if (ins.op() == spv::OpLoopMerge) {
              protectedLabels.insert(ins.w[1]);
              protectedLabels.insert(ins.w[2]);
            }
          }
          if (blk.body.empty()) continue;
          const auto& term = blk.body.back();
          if (term.op() == spv::OpBranch) {
            preds[term.w[1]].insert(blk.labelId);
          } else if (term.op() == spv::OpBranchConditional) {
            preds[term.w[2]].insert(blk.labelId);
            preds[term.w[3]].insert(blk.labelId);
          } else if (term.op() == spv::OpSwitch) {
            preds[term.w[2]].insert(blk.labelId);
            for (uint32_t m = 4; m < term.len(); m += 2)
              preds[term.w[m]].insert(blk.labelId);
          }
        }

        // 2c. Prune dead OpPhi predecessors and eliminate trivial 1-entry OpPhis.
        replaceId.clear();
        for (auto& blk : fn.blocks) {
          const auto& blkPreds = preds[blk.labelId];
          std::vector<Ins> nextBody;
          nextBody.reserve(blk.body.size());
          for (auto& ins : blk.body) {
            if (ins.op() == spv::OpPhi) {
              std::vector<uint32_t> kept;
              kept.push_back(ins.w[0]);
              kept.push_back(ins.w[1]);
              kept.push_back(ins.w[2]);
              for (uint32_t m = 3; m + 1 < ins.len(); m += 2) {
                if (blkPreds.count(ins.w[m + 1])) {
                  kept.push_back(ins.w[m]);
                  kept.push_back(ins.w[m + 1]);
                } else {
                  changed = true;
                }
              }
              if (kept.size() == 5) {
                replaceId[ins.w[2]] = kept[3];
                changed = true;
                continue;
              }
              if (kept.size() > 5) {
                bool allSame = true;
                for (size_t m = 5; m < kept.size(); m += 2)
                  if (kept[m] != kept[3]) { allSame = false; break; }
                if (allSame) {
                  replaceId[ins.w[2]] = kept[3];
                  changed = true;
                  continue;
                }
              }
              ins.w = std::move(kept);
              ins.syncLen();
            }
            nextBody.push_back(std::move(ins));
          }
          blk.body = std::move(nextBody);
        }

        if (!replaceId.empty()) {
          for (auto& blk : fn.blocks)
            for (auto& ins : blk.body)
              visitBodyValueOperands(ins, [&](uint32_t& id) { id = resolveId(id); });
        }

        // 2d. Fuse single-predecessor unconditional-branch blocks (A -> B).
        bool fused = true;
        while (fused) {
          fused = false;
          lblToIdx.clear();
          for (size_t b = 0; b < fn.blocks.size(); b++)
            lblToIdx[fn.blocks[b].labelId] = b;

          preds.clear();
          protectedLabels.clear();
          for (const auto& blk : fn.blocks) {
            for (const auto& ins : blk.body) {
              if (ins.op() == spv::OpSelectionMerge) {
                protectedLabels.insert(ins.w[1]);
              } else if (ins.op() == spv::OpLoopMerge) {
                protectedLabels.insert(ins.w[1]);
                protectedLabels.insert(ins.w[2]);
              }
            }
            if (blk.body.empty()) continue;
            const auto& term = blk.body.back();
            if (term.op() == spv::OpBranch) {
              preds[term.w[1]].insert(blk.labelId);
            } else if (term.op() == spv::OpBranchConditional) {
              preds[term.w[2]].insert(blk.labelId);
              preds[term.w[3]].insert(blk.labelId);
            } else if (term.op() == spv::OpSwitch) {
              preds[term.w[2]].insert(blk.labelId);
              for (uint32_t m = 4; m < term.len(); m += 2)
                preds[term.w[m]].insert(blk.labelId);
            }
          }

          for (size_t a = 0; a < fn.blocks.size(); a++) {
            auto& blkA = fn.blocks[a];
            if (blkA.body.size() < 2 || blkA.body.back().op() != spv::OpBranch)
              continue;
            spv::Op prevOp = blkA.body[blkA.body.size() - 2].op();
            if (prevOp == spv::OpLoopMerge || prevOp == spv::OpSelectionMerge)
              continue;
            uint32_t lblB = blkA.body.back().w[1];
            auto itB = lblToIdx.find(lblB);
            if (itB == lblToIdx.end()) continue;
            size_t b = itB->second;
            if (b == a || b == 0) continue;
            if (protectedLabels.count(lblB)) continue;
            if (preds[lblB].size() != 1u) continue;
            auto& blkB = fn.blocks[b];
            bool hasPhi = false;
            for (size_t m = 1; m < blkB.body.size(); m++) {
              if (blkB.body[m].op() == spv::OpPhi) { hasPhi = true; break; }
            }
            if (hasPhi) continue;

            // Append B's instructions (skipping OpLabel) onto A (replacing OpBranch).
            uint32_t lblA = blkA.labelId;
            blkA.body.pop_back();
            for (size_t m = 1; m < blkB.body.size(); m++)
              blkA.body.push_back(std::move(blkB.body[m]));
            fn.blocks.erase(fn.blocks.begin() + b);

            // Rewrite any OpPhi referencing lblB as predecessor to lblA.
            for (auto& blk : fn.blocks) {
              for (auto& ins : blk.body) {
                if (ins.op() == spv::OpPhi) {
                  for (uint32_t m = 4; m < ins.len(); m += 2)
                    if (ins.w[m] == lblB) ins.w[m] = lblA;
                }
              }
            }
            fused = true;
            changed = true;
            break;
          }
        }

        if (!changed) break;
      }
    }

    // Pass 3: Whole-module dead-store elimination for write-only Private variables
    // (such as unbound MRT outputs demoted by eliminateOutput).
    {
      std::unordered_map<uint32_t, uint32_t> privRoot;
      for (const auto& kv : globalVarClass) {
        if (kv.second == spv::StorageClassPrivate)
          privRoot[kv.first] = kv.first;
      }
      if (!privRoot.empty()) {
        // Propagate Private roots through AccessChains across all functions.
        for (int p = 0; p < 3; p++) {
          for (const auto& fn : funcs) {
            for (const auto& blk : fn.blocks) {
              for (const auto& ins : blk.body) {
                if ((ins.op() == spv::OpAccessChain || ins.op() == spv::OpInBoundsAccessChain)
                 && ins.len() >= 4) {
                  auto it = privRoot.find(ins.w[3]);
                  if (it != privRoot.end())
                    privRoot[ins.w[2]] = it->second;
                }
              }
            }
          }
        }
        std::unordered_set<uint32_t> privRead;
        for (auto& fn : funcs) {
          for (auto& blk : fn.blocks) {
            for (auto& ins : blk.body) {
              spv::Op op = ins.op();
              if (op == spv::OpStore) {
                // Only value operand (w[2]) counts as a read of a private ptr if stored as value.
                auto it = privRoot.find(ins.w[2]);
                if (it != privRoot.end()) privRead.insert(it->second);
              } else if (op == spv::OpAccessChain || op == spv::OpInBoundsAccessChain) {
                for (uint32_t k = 4; k < ins.len(); k++) {
                  auto it = privRoot.find(ins.w[k]);
                  if (it != privRoot.end()) privRead.insert(it->second);
                }
              } else {
                visitBodyValueOperands(ins, [&](uint32_t& id) {
                  auto it = privRoot.find(id);
                  if (it != privRoot.end()) privRead.insert(it->second);
                });
              }
            }
          }
        }
        // Delete OpStore to write-only Private variables.
        for (auto& fn : funcs) {
          for (auto& blk : fn.blocks) {
            std::vector<Ins> kept;
            kept.reserve(blk.body.size());
            for (auto& ins : blk.body) {
              if (ins.op() == spv::OpStore) {
                auto it = privRoot.find(ins.w[1]);
                if (it != privRoot.end() && !privRead.count(it->second))
                  continue;
              }
              kept.push_back(std::move(ins));
            }
            blk.body = std::move(kept);
          }
        }
      }
    }

    // Pass 4: Intra-block CSE for read-only Input / Uniform / PushConstant / UniformConstant
    // OpAccessChain and OpLoad instructions.
    {
      std::unordered_set<uint32_t> readOnlyPtrs;
      for (const auto& kv : globalVarClass) {
        if (kv.second == spv::StorageClassInput
         || kv.second == spv::StorageClassUniform
         || kv.second == spv::StorageClassPushConstant
         || kv.second == spv::StorageClassUniformConstant)
          readOnlyPtrs.insert(kv.first);
      }

      struct VecHash {
        size_t operator()(const std::vector<uint32_t>& v) const {
          size_t h = v.size();
          for (uint32_t x : v)
            h ^= size_t(x) + 0x9e3779b9u + (h << 6) + (h >> 2);
          return h;
        }
      };

      for (auto& fn : funcs) {
        std::unordered_map<uint32_t, uint32_t> replaceId;
        auto resolveId = [&](uint32_t id) -> uint32_t {
          for (int d = 0; d < 16; d++) {
            auto it = replaceId.find(id);
            if (it == replaceId.end() || it->second == id) break;
            id = it->second;
          }
          return id;
        };

        for (auto& blk : fn.blocks) {
          std::unordered_map<std::vector<uint32_t>, uint32_t, VecHash> acMap;
          std::unordered_map<uint64_t, uint32_t> loadMap;
          std::vector<Ins> kept;
          kept.reserve(blk.body.size());

          for (auto& ins : blk.body) {
            visitBodyValueOperands(ins, [&](uint32_t& id) { id = resolveId(id); });
            spv::Op op = ins.op();

            if ((op == spv::OpAccessChain || op == spv::OpInBoundsAccessChain)
             && ins.len() >= 4 && readOnlyPtrs.count(ins.w[3])) {
              readOnlyPtrs.insert(ins.w[2]);
              std::vector<uint32_t> key;
              key.reserve(ins.len() - 1);
              key.push_back(ins.w[1]); // result ptr type
              for (uint32_t k = 3; k < ins.len(); k++)
                key.push_back(ins.w[k]);
              auto it = acMap.find(key);
              if (it != acMap.end()) {
                replaceId[ins.w[2]] = it->second;
                continue;
              }
              acMap[std::move(key)] = ins.w[2];
            } else if (op == spv::OpLoad && ins.len() == 4 && readOnlyPtrs.count(ins.w[3])) {
              uint64_t key = (uint64_t(ins.w[1]) << 32) | uint64_t(ins.w[3]);
              auto it = loadMap.find(key);
              if (it != loadMap.end()) {
                replaceId[ins.w[2]] = it->second;
                continue;
              }
              loadMap[key] = ins.w[2];
            }
            kept.push_back(std::move(ins));
          }
          blk.body = std::move(kept);
        }

        if (!replaceId.empty()) {
          for (auto& blk : fn.blocks)
            for (auto& ins : blk.body)
              visitBodyValueOperands(ins, [&](uint32_t& id) { id = resolveId(id); });
        }
      }
    }

    // Pass 5: Iterative Dead-Code Elimination (DCE) inside each function.
    for (auto& fn : funcs) {
      bool changed = true;
      while (changed) {
        changed = false;
        std::unordered_map<uint32_t, uint32_t> useCount;
        for (auto& blk : fn.blocks) {
          for (auto& ins : blk.body) {
            visitBodyValueOperands(ins, [&](uint32_t& id) { useCount[id]++; });
          }
        }
        for (auto& blk : fn.blocks) {
          std::vector<Ins> kept;
          kept.reserve(blk.body.size());
          for (auto& ins : blk.body) {
            uint32_t resId = getBodyResultId(ins);
            if (resId != 0u && useCount[resId] == 0u && isPureDceOp(ins)) {
              changed = true;
              continue;
            }
            kept.push_back(std::move(ins));
          }
          blk.body = std::move(kept);
        }
      }
    }

    // Pass 6: Prune unreferenced UniformConstant / Private global OpVariables,
    // SpecId decorations on folded constants, and OpName/OpDecorate on deleted IDs.
    std::unordered_set<uint32_t> usedInFuncs;
    for (auto& fn : funcs) {
      for (auto& blk : fn.blocks) {
        for (auto& ins : blk.body)
          visitBodyValueOperands(ins, [&](uint32_t& id) { usedInFuncs.insert(id); });
      }
    }

    // Identify unreferenced non-BuiltIn Input variables on VS/FS stages so we can
    // remove them from OpEntryPoint + global variables and report the exact live
    // input location mask for cross-stage (FS -> VS -> VFD) dead attribute pruning.
    const bool pruneInputs = (stage == VK_SHADER_STAGE_VERTEX_BIT || stage == VK_SHADER_STAGE_FRAGMENT_BIT);
    std::unordered_set<uint32_t> prunedInputVars;
    uint32_t liveInputMask = 0u;
    if (pruneInputs) {
      for (const auto& ins : globalInsts) {
        if (ins.op() == spv::OpVariable && ins.len() >= 4
         && spv::StorageClass(ins.w[3]) == spv::StorageClassInput) {
          uint32_t varId = ins.w[2];
          if (hasBuiltInVar.count(varId))
            continue;
          auto locIt = locOfVar.find(varId);
          bool isSimple = simpleInputPtrTypes.count(ins.w[1]) != 0;
          if (locIt != locOfVar.end() && locIt->second < 32u && isSimple) {
            if (!usedInFuncs.count(varId))
              prunedInputVars.insert(varId);
            else
              liveInputMask |= 1u << locIt->second;
          } else {
            liveInputMask = ~0u;
          }
        }
      }
    }

    std::unordered_set<uint32_t> definedIds;
    std::vector<Ins> cleanGlobals;
    cleanGlobals.reserve(globalInsts.size());

    // First keep non-debug/non-decorate global instructions and record surviving definedIds.
    for (auto& ins : globalInsts) {
      spv::Op op = ins.op();
      if (op == spv::OpVariable && ins.len() >= 4) {
        spv::StorageClass sc = spv::StorageClass(ins.w[3]);
        uint32_t varId = ins.w[2];
        if ((sc == spv::StorageClassUniformConstant || sc == spv::StorageClassPrivate)
         && !usedInFuncs.count(varId) && !entryPointIds.count(varId))
          continue;
        if (sc == spv::StorageClassInput && prunedInputVars.count(varId))
          continue;
      } else if (op == spv::OpEntryPoint && !prunedInputVars.empty()) {
        uint32_t idx = 3;
        while (idx < ins.len()) {
          uint32_t w = ins.w[idx++];
          if ((w & 0xFFu) == 0 || ((w >> 8) & 0xFFu) == 0 || ((w >> 16) & 0xFFu) == 0 || ((w >> 24) & 0xFFu) == 0)
            break;
        }
        std::vector<uint32_t> nw;
        nw.reserve(ins.len());
        for (uint32_t k = 0; k < idx; k++)
          nw.push_back(ins.w[k]);
        for (uint32_t k = idx; k < ins.len(); k++) {
          if (!prunedInputVars.count(ins.w[k]))
            nw.push_back(ins.w[k]);
        }
        ins.w = std::move(nw);
        ins.syncLen();
      }
      cleanGlobals.push_back(std::move(ins));
    }

    auto recordDef = [&](const Ins& ins) {
      spv::Op op = ins.op();
      switch (op) {
        case spv::OpExtInstImport:
        case spv::OpString:
        case spv::OpTypeVoid:
        case spv::OpTypeBool:
        case spv::OpTypeInt:
        case spv::OpTypeFloat:
        case spv::OpTypeVector:
        case spv::OpTypeMatrix:
        case spv::OpTypeImage:
        case spv::OpTypeSampler:
        case spv::OpTypeSampledImage:
        case spv::OpTypeArray:
        case spv::OpTypeRuntimeArray:
        case spv::OpTypeStruct:
        case spv::OpTypePointer:
        case spv::OpTypeFunction:
        case spv::OpLabel:
          if (ins.len() >= 2) definedIds.insert(ins.w[1]);
          break;
        case spv::OpConstant:
        case spv::OpConstantTrue:
        case spv::OpConstantFalse:
        case spv::OpConstantComposite:
        case spv::OpConstantNull:
        case spv::OpSpecConstant:
        case spv::OpSpecConstantTrue:
        case spv::OpSpecConstantFalse:
        case spv::OpSpecConstantOp:
        case spv::OpSpecConstantComposite:
        case spv::OpVariable:
        case spv::OpFunction:
        case spv::OpFunctionParameter:
          if (ins.len() >= 3) definedIds.insert(ins.w[2]);
          break;
        default: {
          uint32_t r = getBodyResultId(ins);
          if (r != 0u) definedIds.insert(r);
          break;
        }
      }
    };

    for (const auto& ins : cleanGlobals)
      recordDef(ins);
    for (const auto& fn : funcs) {
      for (const auto& ins : fn.header) recordDef(ins);
      for (const auto& blk : fn.blocks)
        for (const auto& ins : blk.body) recordDef(ins);
    }

    // Reassemble final SPIR-V stream, dropping SpecId on folded constants
    // and any OpName/OpDecorate targeting removed IDs.
    std::vector<uint32_t> out;
    out.reserve(numWords);
    out.insert(out.end(), header, header + 5);

    for (const auto& ins : cleanGlobals) {
      spv::Op op = ins.op();
      if (op == spv::OpDecorate && ins.len() >= 3) {
        if (!definedIds.count(ins.w[1]))
          continue;
        if (ins.w[2] == spv::DecorationSpecId && foldedSpecIds.count(ins.w[1]))
          continue;
      } else if (op == spv::OpName && ins.len() >= 2) {
        if (!definedIds.count(ins.w[1]))
          continue;
      }
      out.insert(out.end(), ins.w.begin(), ins.w.end());
    }

    for (const auto& fn : funcs) {
      for (const auto& ins : fn.header)
        out.insert(out.end(), ins.w.begin(), ins.w.end());
      for (const auto& blk : fn.blocks)
        for (const auto& ins : blk.body)
          out.insert(out.end(), ins.w.begin(), ins.w.end());
      out.insert(out.end(), fn.endIns.w.begin(), fn.endIns.w.end());
    }

    if (outLiveInputs != nullptr && pruneInputs)
      *outLiveInputs = liveInputMask;

    code = SpirvCodeBuffer(uint32_t(out.size()), out.data());
  }
  
}