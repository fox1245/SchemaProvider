#pragma once
// Private compression helper for sp_grpc (NOT installed).

#include <cstddef>
#include <string>
#include <string_view>

namespace sp::grpc::detail {

enum class CompressionStatus : unsigned char { Ok, Unsupported, ResourceLimit, Corrupt };

bool gzip_supported() noexcept;

CompressionStatus gzip_compress_bounded(std::string_view input,
                                        std::size_t max_output_bytes,
                                        std::string& out);

CompressionStatus gzip_decompress_bounded(std::string_view input,
                                          std::size_t max_output_bytes,
                                          std::string& out);

}  // namespace sp::grpc::detail
