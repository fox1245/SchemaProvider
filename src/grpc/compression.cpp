#include "grpc/compression_internal.h"
#include "sp/build_config.h"

#if SP_BUILD_GRPC_ZLIB
#include <zlib.h>
#endif

#include <algorithm>
#include <limits>

namespace sp::grpc::detail {

bool gzip_supported() noexcept {
#if SP_BUILD_GRPC_ZLIB
  return true;
#else
  return false;
#endif
}

CompressionStatus gzip_compress_bounded(std::string_view input,
                                        std::size_t max_output_bytes,
                                        std::string& out) {
  out.clear();
#if !SP_BUILD_GRPC_ZLIB
  (void)input;
  (void)max_output_bytes;
  return CompressionStatus::Unsupported;
#else
  if (input.size() > static_cast<std::size_t>(std::numeric_limits<uInt>::max())) {
    return CompressionStatus::ResourceLimit;
  }
  z_stream zs{};
  if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
    return CompressionStatus::Corrupt;
  }
  struct Guard {
    z_stream& s;
    ~Guard() { deflateEnd(&s); }
  } guard{zs};

  zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
  zs.avail_in = static_cast<uInt>(input.size());

  std::string compressed;
  char chunk[16384];
  int rc = Z_OK;
  do {
    zs.next_out = reinterpret_cast<Bytef*>(chunk);
    zs.avail_out = sizeof(chunk);
    rc = deflate(&zs, Z_FINISH);
    if (rc == Z_STREAM_ERROR) return CompressionStatus::Corrupt;
    const std::size_t produced = sizeof(chunk) - zs.avail_out;
    if (produced > max_output_bytes || compressed.size() > max_output_bytes - produced) {
      return CompressionStatus::ResourceLimit;
    }
    compressed.append(chunk, produced);
  } while (rc != Z_STREAM_END);

  out = std::move(compressed);
  return CompressionStatus::Ok;
#endif
}

CompressionStatus gzip_decompress_bounded(std::string_view input,
                                          std::size_t max_output_bytes,
                                          std::string& out) {
  out.clear();
#if !SP_BUILD_GRPC_ZLIB
  (void)input;
  (void)max_output_bytes;
  return CompressionStatus::Unsupported;
#else
  if (input.size() > static_cast<std::size_t>(std::numeric_limits<uInt>::max())) {
    return CompressionStatus::ResourceLimit;
  }
  z_stream zs{};
  if (inflateInit2(&zs, 15 + 16) != Z_OK) {
    return CompressionStatus::Corrupt;
  }
  struct Guard {
    z_stream& s;
    ~Guard() { inflateEnd(&s); }
  } guard{zs};

  zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
  zs.avail_in = static_cast<uInt>(input.size());

  std::string decompressed;
  char chunk[16384];
  int rc = Z_OK;
  do {
    zs.next_out = reinterpret_cast<Bytef*>(chunk);
    zs.avail_out = sizeof(chunk);
    rc = inflate(&zs, Z_NO_FLUSH);
    if (rc != Z_OK && rc != Z_STREAM_END) {
      return CompressionStatus::Corrupt;
    }
    const std::size_t produced = sizeof(chunk) - zs.avail_out;
    if (produced > max_output_bytes || decompressed.size() > max_output_bytes - produced) {
      return CompressionStatus::ResourceLimit;
    }
    decompressed.append(chunk, produced);
  } while (rc != Z_STREAM_END);

  if (zs.avail_in != 0) return CompressionStatus::Corrupt;
  out = std::move(decompressed);
  return CompressionStatus::Ok;
#endif
}

}  // namespace sp::grpc::detail
