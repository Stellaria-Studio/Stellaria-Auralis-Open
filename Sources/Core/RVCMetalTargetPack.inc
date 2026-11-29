// Private v2 compiler-contract loader. Included in RVCNativeTargetPack.cpp's
// existing namespace; v1 CUDA identities and public pack types stay unchanged.
std::string PackSchemaV2(std::string_view schema) {
  std::string value(schema);
  if (value.ends_with(".v1")) value.back() = '2';
  return value;
}

struct MetalPackRecord {
  const ArtifactContract* contract = nullptr;
  std::string codeHash, contractHash;
};

QByteArray MetalRecordIdentity(const MetalPackRecord& record) {
  QByteArray value("{\"abi\":");
  value += Quoted(record.contract->abiName);
  value += ",\"codeSHA256\":"; value += Quoted(record.codeHash);
  value += ",\"entryPoint\":"; value += Quoted(record.contract->entry);
  value += ",\"executionContractSHA256\":"; value += Quoted(record.contractHash);
  value += ",\"opFamily\":"; value += Quoted(record.contract->family);
  value += '}';
  return value;
}

QByteArray MetalPackIdentity(const std::vector<MetalPackRecord>& records,
                            std::string_view compilerPack, std::string_view profile,
                            std::string_view schema) {
  QByteArray value("{\"compilerTargetPackDigest\":"); value += Quoted(compilerPack);
  value += ",\"profile\":"; value += Quoted(profile); value += ",\"records\":[";
  for (size_t i=0;i<records.size();++i) { if(i)value+=',';value+=MetalRecordIdentity(records[i]); }
  value += "],\"schema\":";value += Quoted(schema);value += ",\"target\":\"metal\"}";
  return value;
}

QByteArray MetalArtifactIdentity(const MetalPackRecord& record, std::string_view pack) {
  auto value=MetalRecordIdentity(record);value.chop(1);
  value += ",\"schema\":\"com.stellaria.stsl.tensor-artifact.identity.v2\",\"targetPackDigest\":";
  value += Quoted(pack);value += '}';return value;
}

QByteArray MetalRealizationIdentity(std::string_view key, std::string_view device,
                                   std::string_view pack, std::string_view compilerPack,
                                   std::string_view profile) {
  QByteArray value("{\"artifactKey\":");value+=Quoted(key);
  value+=",\"backend\":\"basicx-stsl-metal-execution-contract\",\"compilerTargetPackDigest\":";value+=Quoted(compilerPack);
  value+=",\"deviceCacheKey\":";value+=Quoted(device);value+=",\"profile\":";value+=Quoted(profile);
  value+=",\"schema\":\"com.stellaria.basicx.tensor-realization.identity.v2\",\"target\":\"metal\",\"targetPackDigest\":";
  value+=Quoted(pack);value+='}';return value;
}

bool ReadMetalPackFile(const QString& root, const std::string& relative,
                       qint64* total, QByteArray* bytes, std::string* error) {
  const QFileInfo info(QDir(root).filePath(QString::fromStdString(relative)));
  if(!info.isFile()||info.isSymLink()||info.size()<=0||info.size()>kMaximumArtifactBytes)
    return Fail(error,"Metal code/contract is missing, linked, empty or oversized");
  const auto canonical=QDir::fromNativeSeparators(info.canonicalFilePath());
  if(canonical.isEmpty()||!canonical.startsWith(QDir::fromNativeSeparators(root)+'/',Qt::CaseInsensitive))
    return Fail(error,"Metal code/contract escapes its pack root");
  *total+=info.size();
  if(*total>kMaximumTargetPackBytes)return Fail(error,"Metal code/contract pack exceeds total size limit");
  QFile file(canonical);
  if(!file.open(QIODevice::ReadOnly))return Fail(error,"Metal code/contract cannot be opened");
  *bytes=file.read(kMaximumArtifactBytes+1);
  if(bytes->size()!=info.size())return Fail(error,"Metal code/contract changed or could not be read safely");
  return true;
}

bool LoadMetalNativeTargetPack(const QJsonObject& root, const QString& manifest,
    const QString& directory, const std::string& device, RVCNativeTargetPack* output,
    std::string* error, const std::vector<std::string>& expectedKeys,
    std::span<const ArtifactContract> contracts, std::string_view documentSchema,
    std::string_view identitySchema) {
#if !AURALIS_HAS_STSL_CONTRACT_BRIDGE
  return Fail(error,"Metal target packs require the canonical BasicX StSL contract bridge");
#else
  if(!HasExactKeys(root,{"artifactCount","artifacts","compilerTargetPackDigest","profile","schema","target","targetPackDigest"})||
      root.value("schema").toString().toStdString()!=PackSchemaV2(documentSchema)||
      root.value("target").toString()!=QStringLiteral("metal")||
      !root.value("artifactCount").isDouble()||root.value("artifactCount").toDouble()!=double(contracts.size())||
      !root.value("artifacts").isArray())return Fail(error,"Metal target-pack header contract mismatch");
  const auto compilerPack=root.value("compilerTargetPackDigest").toString().toStdString();
  const auto productPack=root.value("targetPackDigest").toString().toStdString();
  const auto profile=root.value("profile").toString().toStdString();
  if(!IsLowerHexSHA256(compilerPack)||!IsLowerHexSHA256(productPack)||profile.empty()||profile.size()>64||
      !std::all_of(profile.begin(),profile.end(),[](unsigned char c){return std::isalnum(c)||c=='_'||c=='.'||c=='-';}))
    return Fail(error,"Metal compiler/product pack digest or profile is invalid");
  const auto records=root.value("artifacts").toArray();
  if(records.size()!=qsizetype(contracts.size()))return Fail(error,"Metal target-pack artifact count mismatch");
  std::vector<MetalPackRecord> identities;std::vector<Stellaria::BasicX::TensorKernelArtifact> artifacts;
  std::set<std::string> families,keys;qint64 total=0;
  for(const auto& value:records) {
    if(!value.isObject())return Fail(error,"Metal target-pack artifact is not an object");
    const auto item=value.toObject();
    if(!HasExactKeys(item,{"abi","artifactKey","code","codeSHA256","entryPoint","executionContract","executionContractSHA256","genericStSLFallback","inlinePtxSpecialization","opFamily"}))
      return Fail(error,"Metal target-pack artifact contract is not exact");
    const auto family=item.value("opFamily").toString().toStdString();
    const auto* contract=FindContract(family,contracts);
    // A deliberate Metal-v2 inference candidate, never a replacement for
    // CUDA/v1 or AVF entries. Identity still includes the exact entry/code/
    // compiler contract; unlisted variants continue to fail closed.
    const bool audioSchema=documentSchema=="com.stellaria.stsl.rvc-target-pack.v1"||
        documentSchema=="com.stellaria.stsl.hubert-target-pack.v1"||
        documentSchema=="com.stellaria.stsl.fcpe-target-pack.v1"||
        documentSchema=="com.stellaria.stsl.rmvpe-target-pack.v1";
    if(contract&&audioSchema&&family==kMetalTiledConv1DContract.family&&
        item.value("entryPoint").toString().toStdString()==kMetalTiledConv1DContract.entry)
      contract=&kMetalTiledConv1DContract;
    if(contract&&audioSchema&&family==kMetalWideConv1DContract.family&&
        item.value("entryPoint").toString().toStdString()==kMetalWideConv1DContract.entry)
      contract=&kMetalWideConv1DContract;
    if(contract&&audioSchema&&family==kMetalCachedLayerNormLastContract.family&&
        contract->abi==ArtifactABI::StSLStructuredLayerNormLastF16&&
        item.value("entryPoint").toString().toStdString()==kMetalCachedLayerNormLastContract.entry)
      contract=&kMetalCachedLayerNormLastContract;
    if(contract&&audioSchema)for(const auto* candidate:{&kMetalWideLinearContract,&kMetalWideStackedLinearContract,&kMetalParallelAttentionCoreContract})
      if(family==candidate->family&&contract->abi==Stellaria::BasicX::TensorKernelArtifactSemanticABI(candidate->abi)&&
          item.value("entryPoint").toString().toStdString()==candidate->entry)
        contract=candidate;
    if(!contract||!families.insert(family).second)return Fail(error,"Metal pack has an unknown or duplicate family");
    const std::string entry(contract->entry),codePath="artifacts/"+entry+".metal",contractPath="artifacts/"+entry+".contract.json";
    const auto codeHash=item.value("codeSHA256").toString().toStdString();
    const auto metadataHash=item.value("executionContractSHA256").toString().toStdString();
    const auto key=item.value("artifactKey").toString().toStdString();
    if(item.value("abi").toString().toStdString()!=contract->abiName||item.value("entryPoint").toString().toStdString()!=entry||
        item.value("code").toString().toStdString()!=codePath||item.value("executionContract").toString().toStdString()!=contractPath||
        !IsLowerHexSHA256(codeHash)||!IsLowerHexSHA256(metadataHash)||!IsLowerHexSHA256(key)||
        !item.value("genericStSLFallback").isBool()||!item.value("genericStSLFallback").toBool()||
        !item.value("inlinePtxSpecialization").isBool()||item.value("inlinePtxSpecialization").toBool()||!keys.insert(key).second)
      return Fail(error,"Metal artifact ABI/path/hash/policy mismatch");
    QByteArray code,metadata;
    if(!ReadMetalPackFile(directory,codePath,&total,&code,error)||!ReadMetalPackFile(directory,contractPath,&total,&metadata,error))return false;
    if(SHA256(code)!=codeHash||SHA256(metadata)!=metadataHash)return Fail(error,"Metal code/contract content hash mismatch");
    QJsonParseError parseError;const auto document=QJsonDocument::fromJson(metadata,&parseError);
    const auto compiled=document.object().value("_stsl").toObject().value("executionContract").toObject();
    if(parseError.error!=QJsonParseError::NoError||!document.isObject()||compiled.isEmpty()||
        compiled.value("hardware").toObject().value("targetProfile").toString().toStdString()!=profile||
        compiled.value("targetPackDigest").toString().toStdString()!=compilerPack)
      return Fail(error,"Metal compiler contract profile or target-pack mismatch");
    // Distributable v2 packs bind compiler contracts; no pre-bound identity is
    // rewritten to make the product's content identity fit a compiler digest.
    for(const char* name:{"artifactKey","realizationKey","deviceKey","runtimeDigest"})
      if(!compiled.value(name).isString()||!compiled.value(name).toString().isEmpty())
        return Fail(error,"Metal pack requires an unbound compiler execution contract");
    MetalPackRecord identity{contract,codeHash,metadataHash};
    if(SHA256(MetalArtifactIdentity(identity,productPack))!=key)return Fail(error,"Metal artifact identity mismatch");
    Stellaria::BasicX::TensorKernelArtifact artifact;
    artifact.opFamily=family;artifact.entryPoint=entry;artifact.abi=contract->abi;artifact.artifactKey=key;
    artifact.targetPackDigest=compilerPack;artifact.deviceCacheKey=device;
    artifact.realizationKey=SHA256(MetalRealizationIdentity(key,device,productPack,compilerPack,profile));
    artifact.executionContractJson=metadata.toStdString();artifact.ptx.assign(code.begin(),code.end());
    artifact.genericStSLFallback=1;artifact.inlinePtxSpecialization=0;
    Stellaria::BasicX::StSLKernelExecutionContract resolved;
    if(!Stellaria::BasicX::ResolveStSLKernelExecutionContract(artifact,"metal",&resolved,error))return false;
    if(!resolved.declaredBindingsComplete)return Fail(error,"Metal execution contract has incomplete declared bindings");
    identities.push_back(std::move(identity));artifacts.push_back(std::move(artifact));
  }
  if(SHA256(MetalPackIdentity(identities,compilerPack,profile,PackSchemaV2(identitySchema)))!=productPack)
    return Fail(error,"Metal product target-pack aggregate identity mismatch");
  if(!expectedKeys.empty()) {
    const std::set<std::string> expected(expectedKeys.begin(),expectedKeys.end());
    if(expected.size()!=expectedKeys.size()||expected!=keys)return Fail(error,"Metal pack does not match Capability Plan ArtifactKeys");
  }
  RVCNativeTargetPack result;result.manifestPath=std::filesystem::path(manifest.toStdWString());
  result.target="metal";result.profile=profile;result.targetPackDigest=productPack;result.artifacts=std::move(artifacts);
  *output=std::move(result);return true;
#endif
}
