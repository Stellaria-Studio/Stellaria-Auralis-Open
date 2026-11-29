#pragma once

#include "RHI/Extensions/Stellaria SPX/Core/SPXSafeTensor.h"
#include <QTemporaryFile>
#include <algorithm>
#include <array>
#include <fstream>
#include <limits>

namespace auralis {

// Compatibility for BasicX releases exposing only whole-file Open. Preparation
// streams a bounded member to temporary storage; inference keeps referencing
// the authenticated original package, never the temporary file.
template <class Reader>
bool OpenSafeTensorSlice(const Reader& reader, const std::filesystem::path& path,
                         uint64_t offset, uint64_t bytes,
                         spx::SafeTensorIndex* index, std::string* error) {
  if constexpr (requires { reader.OpenSlice(path, offset, bytes, index, error); }) {
    return reader.OpenSlice(path, offset, bytes, index, error);
  } else {
    auto fail = [&](const char* message) {
      if (error) *error = message;
      return false;
    };
    std::error_code ec;
    if (!index || std::filesystem::is_symlink(path, ec) || ec ||
        !std::filesystem::is_regular_file(path, ec) || ec)
      return fail("safetensors slice path is invalid");
    const auto fileBytes = std::filesystem::file_size(path, ec);
    if (ec || bytes < 9 || bytes > spx::SafeTensorLimits{}.maximumFileBytes ||
        offset > fileBytes || bytes > fileBytes - offset ||
        offset > uint64_t(std::numeric_limits<std::streamoff>::max()))
      return fail("safetensors slice is outside bounded file range");
    std::ifstream source(path, std::ios::binary);
    source.seekg(static_cast<std::streamoff>(offset));
    QTemporaryFile temporary;
    if (!source || !temporary.open())
      return fail("cannot open safetensors slice preparation storage");
    std::array<char, 65536> buffer{};
    for (uint64_t remaining = bytes; remaining;) {
      const auto count = static_cast<std::streamsize>(
          std::min<uint64_t>(remaining, buffer.size()));
      source.read(buffer.data(), count);
      if (source.gcount() != count ||
          temporary.write(buffer.data(), count) != count)
        return fail("safetensors slice preparation was truncated");
      remaining -= static_cast<uint64_t>(count);
    }
    if (!temporary.flush()) return fail("cannot flush safetensors slice");
#ifdef _WIN32
    const std::filesystem::path temporaryPath(temporary.fileName().toStdWString());
#else
    const std::filesystem::path temporaryPath(temporary.fileName().toStdString());
#endif
    spx::SafeTensorIndex parsed;
    if (!reader.Open(temporaryPath, &parsed, error)) return false;
    // Open validates every range against the member, before rebasing to the
    // outer archive. Keep fileBytes as the outer size for ReadTensor checks.
    parsed.path = path;
    parsed.fileBytes = fileBytes;
    parsed.dataRegionOffset += offset;
    *index = std::move(parsed);
    return true;
  }
}
} // namespace auralis
