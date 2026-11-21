#include "g1m_mesh.h"

#include <algorithm>

namespace {

constexpr uint64_t kMaxFileBytes = 512ull * 1024 * 1024;
constexpr uint32_t kMaxChunks = 1024;
constexpr uint32_t kMaxSections = 128;
constexpr uint32_t kMaxBuffers = 4096;

struct VertexBuffer {
  uint32_t stride = 0;
  uint32_t count = 0;
  size_t offset = 0;
  size_t bytes = 0;
};

struct IndexBuffer {
  uint32_t stride = 0;
  uint32_t count = 0;
  size_t offset = 0;
};

struct VertexLayout {
  std::vector<uint32_t> buffers;
};

struct Submesh {
  uint32_t vertexBufferIndex = 0;
  uint32_t indexBufferIndex = 0;
  uint32_t topology = 0;
  uint32_t vertexBufferOffset = 0;
  uint32_t vertexCount = 0;
  uint32_t indexBufferOffset = 0;
  uint32_t indexCount = 0;
};

class Reader {
 public:
  Reader(const std::vector<uint8_t>& data, bool little) : data_(data), little_(little) {}

  bool Range(size_t offset, size_t length, size_t end) const {
    return end <= data_.size() && offset <= end && length <= end - offset;
  }

  bool Magic(size_t offset, const char* magic) const {
    return Range(offset, 4, data_.size()) && std::memcmp(data_.data() + offset, magic, 4) == 0;
  }

  bool U16(size_t offset, size_t end, uint16_t& value) const {
    if (!Range(offset, 2, end)) return false;
    const uint8_t* p = data_.data() + offset;
    value = little_ ? static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8))
                    : static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
    return true;
  }

  bool U32(size_t offset, size_t end, uint32_t& value) const {
    if (!Range(offset, 4, end)) return false;
    const uint8_t* p = data_.data() + offset;
    if (little_) {
      value = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
              (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
    } else {
      value = (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
              (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
    }
    return true;
  }

 private:
  const std::vector<uint8_t>& data_;
  bool little_;
};

bool Fail(std::string& error, const std::string& message) {
  error = message;
  return false;
}

bool BufferBytes(uint32_t stride, uint32_t count, size_t end, size_t offset, size_t& bytes) {
  const uint64_t value = static_cast<uint64_t>(stride) * count;
  if (value > end || value > SIZE_MAX) return false;
  bytes = static_cast<size_t>(value);
  return offset <= end && bytes <= end - offset;
}

bool ParseVertexBuffers(const Reader& reader, size_t body, size_t end, uint32_t sectionCount,
                        uint32_t version, std::vector<VertexBuffer>& buffers,
                        std::string& error) {
  if (sectionCount == 0 || sectionCount > kMaxBuffers) return Fail(error, "invalid VB count");
  const size_t headerBytes = version > 0x30303430 ? 16 : 12;
  size_t pos = body;
  size_t repository = 0;
  uint32_t produced = 0;
  while (produced < sectionCount) {
    uint32_t unknown = 0, stride = 0, count = 0;
    if (!reader.U32(pos, end, unknown) || !reader.U32(pos + 4, end, stride) ||
        !reader.U32(pos + 8, end, count) || !reader.Range(pos, headerBytes, end)) {
      return Fail(error, "truncated VB header");
    }
    pos += headerBytes;
    size_t bytes = 0;
    if (stride == 0 || !BufferBytes(stride, count, end, pos, bytes)) {
      return Fail(error, "invalid VB data range");
    }
    buffers.push_back({stride, count, pos, bytes});
    if (stride == 1) repository = pos;
    pos += bytes;
    ++produced;

    while (produced < sectionCount) {
      uint32_t flag = 0;
      if (!reader.U32(pos, end, flag) || flag != 0x80000000) break;
      if (!reader.Range(pos, headerBytes, end) || !reader.U32(pos + 4, end, stride) ||
          !reader.U32(pos + 8, end, count)) {
        return Fail(error, "truncated segmented VB header");
      }
      pos += headerBytes;
      if (stride == 0 || !BufferBytes(stride, count, end, repository, bytes) || repository == 0) {
        return Fail(error, "invalid segmented VB data range");
      }
      buffers.push_back({stride, count, repository, bytes});
      repository += bytes;
      ++produced;
    }
  }
  return true;
}

bool ParseVertexLayouts(const Reader& reader, size_t body, size_t end, uint32_t sectionCount,
                        std::vector<VertexLayout>& layouts, std::string& error) {
  if (sectionCount == 0 || sectionCount > kMaxBuffers) return Fail(error, "invalid layout count");
  size_t pos = body;
  for (uint32_t i = 0; i < sectionCount; ++i) {
    uint32_t bufferCount = 0;
    if (!reader.U32(pos, end, bufferCount) || bufferCount == 0 || bufferCount > 32) {
      return Fail(error, "invalid layout stream count");
    }
    pos += 4;
    VertexLayout layout{};
    layout.buffers.reserve(bufferCount);
    for (uint32_t stream = 0; stream < bufferCount; ++stream) {
      uint32_t index = 0;
      if (!reader.U32(pos, end, index)) return Fail(error, "truncated layout stream list");
      pos += 4;
      layout.buffers.push_back(index);
    }
    uint32_t attributeCount = 0;
    if (!reader.U32(pos, end, attributeCount) || attributeCount > 256) {
      return Fail(error, "invalid vertex attribute count");
    }
    pos += 4;
    const uint64_t bytes = static_cast<uint64_t>(attributeCount) * 8;
    if (bytes > SIZE_MAX || !reader.Range(pos, static_cast<size_t>(bytes), end)) {
      return Fail(error, "truncated vertex attributes");
    }
    pos += static_cast<size_t>(bytes);
    layouts.push_back(std::move(layout));
  }
  return true;
}

bool ParseIndexBuffers(const Reader& reader, size_t body, size_t end, uint32_t sectionCount,
                       uint32_t version, std::vector<IndexBuffer>& buffers, std::string& error) {
  if (sectionCount == 0 || sectionCount > kMaxBuffers) return Fail(error, "invalid IB count");
  const size_t headerBytes = version > 0x30303430 ? 12 : 8;
  size_t pos = body;
  for (uint32_t i = 0; i < sectionCount; ++i) {
    uint32_t count = 0, bits = 0;
    if (!reader.Range(pos, headerBytes, end) || !reader.U32(pos, end, count) ||
        !reader.U32(pos + 4, end, bits) || (bits != 16 && bits != 32)) {
      return Fail(error, "invalid IB header");
    }
    pos += headerBytes;
    const uint32_t stride = bits / 8;
    size_t bytes = 0;
    if (!BufferBytes(stride, count, end, pos, bytes)) return Fail(error, "invalid IB data range");
    buffers.push_back({stride, count, pos});
    pos += bytes;
    const size_t aligned = (pos + 3) & ~size_t{3};
    if (aligned < pos || aligned > end) return Fail(error, "invalid IB alignment");
    pos = aligned;
  }
  return true;
}

bool ParseSubmeshes(const Reader& reader, size_t body, size_t end, uint32_t sectionCount,
                    std::vector<Submesh>& submeshes, std::string& error) {
  if (sectionCount == 0 || sectionCount > kMaxBuffers) return Fail(error, "invalid submesh count");
  const uint64_t bytes = static_cast<uint64_t>(sectionCount) * 56;
  if (bytes > SIZE_MAX || !reader.Range(body, static_cast<size_t>(bytes), end)) {
    return Fail(error, "truncated submesh table");
  }
  submeshes.reserve(sectionCount);
  for (uint32_t i = 0; i < sectionCount; ++i) {
    uint32_t f[14] = {};
    for (uint32_t field = 0; field < 14; ++field) {
      if (!reader.U32(body + (static_cast<size_t>(i) * 14 + field) * 4, end, f[field])) {
        return Fail(error, "truncated submesh record");
      }
    }
    submeshes.push_back({f[1], f[7], f[9], f[10], f[11], f[12], f[13]});
  }
  return true;
}

bool ReadFile(const std::filesystem::path& path, std::vector<uint8_t>& bytes, std::string& error) {
  FILE* file = nullptr;
  if (fopen_s(&file, path.string().c_str(), "rb") != 0 || file == nullptr) {
    return Fail(error, "cannot open file");
  }
  std::fseek(file, 0, SEEK_END);
  const long size = std::ftell(file);
  std::fseek(file, 0, SEEK_SET);
  if (size <= 0 || static_cast<uint64_t>(size) > kMaxFileBytes) {
    std::fclose(file);
    return Fail(error, "invalid file size");
  }
  bytes.resize(static_cast<size_t>(size));
  const size_t got = std::fread(bytes.data(), 1, bytes.size(), file);
  std::fclose(file);
  return got == bytes.size() ? true : Fail(error, "short file read");
}

bool BuildParts(G1mModel& model, const std::vector<VertexBuffer>& vbs,
                const std::vector<IndexBuffer>& ibs, const std::vector<VertexLayout>& layouts,
                const std::vector<Submesh>& submeshes, bool little) {
  const Reader reader(model.bytes, little);
  const size_t fileEnd = model.bytes.size();
  model.parts.reserve(submeshes.size());
  for (size_t i = 0; i < submeshes.size(); ++i) {
    const Submesh& submesh = submeshes[i];
    G1mPart part{};
    part.index = static_cast<uint32_t>(i);
    if (submesh.indexCount == 0) {
      part.error = "empty submesh";
      model.parts.push_back(std::move(part));
      continue;
    }
    if (submesh.vertexBufferIndex >= layouts.size() || submesh.indexBufferIndex >= ibs.size()) {
      part.error = "buffer index out of range";
      model.parts.push_back(std::move(part));
      continue;
    }
    const VertexLayout& layout = layouts[submesh.vertexBufferIndex];
    if (layout.buffers.size() != 1 || layout.buffers[0] >= vbs.size()) {
      part.error = "multiple or invalid vertex streams";
      model.parts.push_back(std::move(part));
      continue;
    }
    const VertexBuffer& vb = vbs[layout.buffers[0]];
    const IndexBuffer& ib = ibs[submesh.indexBufferIndex];
    const uint64_t vertexEnd = static_cast<uint64_t>(submesh.vertexBufferOffset) + submesh.vertexCount;
    const uint64_t indexEnd = static_cast<uint64_t>(submesh.indexBufferOffset) + submesh.indexCount;
    if (submesh.vertexCount == 0 || vertexEnd > vb.count || indexEnd > ib.count ||
        (submesh.topology != 3 && submesh.topology != 4)) {
      part.error = "invalid submesh range or topology";
      model.parts.push_back(std::move(part));
      continue;
    }

    bool indicesValid = true;
    bool indicesRead = true;
    for (uint32_t index = 0; index < submesh.indexCount; ++index) {
      const size_t offset = ib.offset + (static_cast<size_t>(submesh.indexBufferOffset) + index) * ib.stride;
      uint32_t value = 0;
      if (ib.stride == 2) {
        uint16_t shortValue = 0;
        if (!reader.U16(offset, fileEnd, shortValue)) {
          indicesRead = false;
          break;
        }
        value = shortValue;
      } else if (!reader.U32(offset, fileEnd, value)) {
        indicesRead = false;
        break;
      }
      if (submesh.topology == 4 && value == (ib.stride == 2 ? 0xFFFFu : 0xFFFFFFFFu)) continue;
      if (value >= vb.count) {
        indicesValid = false;
        break;
      }
    }
    if (!indicesRead) part.error = "truncated indices";
    else if (!indicesValid) part.error = "index references a vertex outside the source buffer";

    part.stride = vb.stride;
    part.vertexCount = submesh.vertexCount;
    part.indexCount = submesh.indexCount;
    part.topology = submesh.topology;
    part.index32 = ib.stride == 4;
    part.vb = model.bytes.data() + vb.offset;
    part.ib = model.bytes.data() + ib.offset + static_cast<size_t>(submesh.indexBufferOffset) * ib.stride;
    part.vbBytes = vb.bytes;
    part.ibBytes = static_cast<size_t>(submesh.indexCount) * ib.stride;
    model.parts.push_back(std::move(part));
  }
  return true;
}

}  // namespace

bool ParseG1mMesh(const std::filesystem::path& path, G1mModel& model, std::string& error) {
  model = G1mModel{};
  error.clear();
  if (!ReadFile(path, model.bytes, error)) return false;
  if (model.bytes.size() < 24) return Fail(error, "truncated G1M header");

  bool little = false;
  if (std::memcmp(model.bytes.data(), "_M1G", 4) == 0) little = true;
  else if (std::memcmp(model.bytes.data(), "G1M_", 4) == 0) little = false;
  else return Fail(error, "not a G1M file");

  const Reader reader(model.bytes, little);
  const size_t fileEnd = model.bytes.size();
  uint32_t chunkTable = 0, chunkCount = 0;
  if (!reader.U32(12, fileEnd, chunkTable) || !reader.U32(20, fileEnd, chunkCount) ||
      chunkCount == 0 || chunkCount > kMaxChunks) {
    return Fail(error, "invalid G1M chunk table");
  }

  size_t pos = chunkTable;
  size_t geometry = 0, geometryBytes = 0;
  for (uint32_t i = 0; i < chunkCount; ++i) {
    uint32_t chunkBytes = 0;
    if (!reader.U32(pos + 8, fileEnd, chunkBytes) || chunkBytes < 12 ||
        !reader.Range(pos, chunkBytes, fileEnd)) {
      return Fail(error, "invalid G1M chunk");
    }
    if (reader.Magic(pos, "GM1G") || reader.Magic(pos, "G1MG")) {
      geometry = pos;
      geometryBytes = chunkBytes;
      break;
    }
    pos += chunkBytes;
  }
  if (geometry == 0) return Fail(error, "G1MG chunk not found");

  const size_t geometryEnd = geometry + geometryBytes;
  uint32_t version = 0, sectionCount = 0;
  if (!reader.U32(geometry + 4, geometryEnd, version) ||
      !reader.U32(geometry + 0x2C, geometryEnd, sectionCount) || sectionCount == 0 ||
      sectionCount > kMaxSections || !reader.Range(geometry, 0x30, geometryEnd)) {
    return Fail(error, "invalid G1MG header");
  }

  std::vector<VertexBuffer> vbs;
  std::vector<IndexBuffer> ibs;
  std::vector<VertexLayout> layouts;
  std::vector<Submesh> submeshes;
  pos = geometry + 0x30;
  for (uint32_t i = 0; i < sectionCount; ++i) {
    uint32_t id = 0, sectionBytes = 0, count = 0;
    if (!reader.U32(pos, geometryEnd, id) || !reader.U32(pos + 4, geometryEnd, sectionBytes) ||
        !reader.U32(pos + 8, geometryEnd, count) || sectionBytes < 12 ||
        !reader.Range(pos, sectionBytes, geometryEnd)) {
      return Fail(error, "invalid G1MG section");
    }
    const size_t body = pos + 12;
    const size_t end = pos + sectionBytes;
    switch (id) {
      case 0x10004:
        if (!ParseVertexBuffers(reader, body, end, count, version, vbs, error)) return false;
        break;
      case 0x10005:
        if (!ParseVertexLayouts(reader, body, end, count, layouts, error)) return false;
        break;
      case 0x10007:
        if (!ParseIndexBuffers(reader, body, end, count, version, ibs, error)) return false;
        break;
      case 0x10008:
        if (!ParseSubmeshes(reader, body, end, count, submeshes, error)) return false;
        break;
      default:
        break;
    }
    pos = end;
  }
  if (vbs.empty() || ibs.empty() || layouts.empty() || submeshes.empty()) {
    return Fail(error, "G1MG geometry sections are incomplete");
  }
  return BuildParts(model, vbs, ibs, layouts, submeshes, little);
}
