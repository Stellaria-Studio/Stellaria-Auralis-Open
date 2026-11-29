#include "VoiceAdapterPackage.h"

#include "ZipStoredArchive.h"

#include <QCryptographicHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QtEndian>

#include <algorithm>
#include <bit>
#include <cctype>
#include <cmath>
#include <limits>
#include <utility>

namespace auralis {
namespace {

bool Fail(std::string* error, std::string message) {
    if (error) *error = std::move(message);
    return false;
}

} // namespace

bool LoadVoiceAdapterPackage(const std::filesystem::path& path,
                             uint32_t expectedDimensions,
                             VoiceAdapterPackage* package,
                             std::string* error) {
    if (!package || expectedDimensions == 0u || expectedDimensions > 16384u)
        return Fail(error, "invalid .ava load request");
    std::string extension = path.extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char value) {
                       return static_cast<char>(std::tolower(value));
                   });
    std::error_code statusError;
    const auto status = std::filesystem::symlink_status(path, statusError);
    if (extension != ".ava" || statusError ||
        std::filesystem::is_symlink(status) ||
        !std::filesystem::is_regular_file(status))
        return Fail(error, "voice adapter must be a regular .ava file");

    ZipStoredArchive archive;
    if (!archive.Open(path, error)) return false;
    if (archive.Entries().size() != 2u)
        return Fail(error, "unexpected .ava package members");
    const ZipEntry* manifestEntry = nullptr;
    const ZipEntry* tensorEntry = nullptr;
    for (const auto& entry : archive.Entries()) {
        if (entry.name == "manifest.json") manifestEntry = &entry;
        else if (entry.name == "tensors/voice.float32le") tensorEntry = &entry;
        else return Fail(error, "unexpected .ava package member");
    }
    if (!manifestEntry || !tensorEntry || manifestEntry->uncompressedSize > (256u << 10u))
        return Fail(error, "incomplete or oversized .ava manifest");
    std::vector<uint8_t> manifestBytes;
    std::vector<uint8_t> tensorBytes;
    if (!archive.Read(*manifestEntry, &manifestBytes, error) ||
        !archive.Read(*tensorEntry, &tensorBytes, error))
        return false;

    QJsonParseError parseError;
    const auto document = QJsonDocument::fromJson(
        QByteArray(reinterpret_cast<const char*>(manifestBytes.data()),
                   static_cast<qsizetype>(manifestBytes.size())), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject())
        return Fail(error, "invalid .ava JSON manifest");
    const auto manifest = document.object();
    if (manifest.value("schema").toString() !=
            QStringLiteral("stellaria.auralis.voice-adapter.package.v1") ||
        manifest.value("tensor").toString() !=
            QStringLiteral("tensors/voice.float32le") ||
        manifest.value("tensorEncoding").toString() !=
            QStringLiteral("float32-little-endian") ||
        manifest.value("voiceDimensions").toInteger(-1) != expectedDimensions)
        return Fail(error, "unsupported or incompatible .ava manifest");
    const uint64_t expectedBytes = static_cast<uint64_t>(expectedDimensions) * 4u;
    if (tensorBytes.size() != expectedBytes)
        return Fail(error, ".ava voice tensor size mismatch");
    const QByteArray digest = QCryptographicHash::hash(
        QByteArray(reinterpret_cast<const char*>(tensorBytes.data()),
                   static_cast<qsizetype>(tensorBytes.size())),
        QCryptographicHash::Sha256).toHex();
    if (QString::fromLatin1(digest) != manifest.value("tensorSHA256").toString())
        return Fail(error, ".ava voice tensor checksum mismatch");

    VoiceAdapterPackage result;
    result.character = manifest.value("character").toString().toStdString();
    result.architecture =
        manifest.value("adapterArchitecture").toString().toStdString();
    result.compatibleFoundation =
        manifest.value("compatibleFoundation").toString().toStdString();
    result.internalOnly = manifest.value("internalOnly").toBool(true);
    result.rightsConfirmed = manifest.value("rightsConfirmed").toBool(false);
    result.voice.resize(expectedDimensions);
    for (uint32_t index = 0; index < expectedDimensions; ++index) {
        const quint32 bits = qFromLittleEndian<quint32>(
            tensorBytes.data() + static_cast<size_t>(index) * 4u);
        result.voice[index] = std::bit_cast<float>(bits);
        if (!std::isfinite(result.voice[index]))
            return Fail(error, ".ava voice tensor contains non-finite data");
    }
    *package = std::move(result);
    if (error) error->clear();
    return true;
}

} // namespace auralis
