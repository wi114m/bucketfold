#pragma once

// Parsing of S3 XML responses with XmlLite (part of Windows, no extra dependency).

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/result.h"
#include "storage/storage_provider.h"

namespace bf::storage {

struct S3ErrorInfo {
    std::string code;     // "NoSuchKey"
    std::string message;  // human-readable
    std::string requestId;
};

// <ListBucketResult> from ListObjectsV2. Decodes keys/prefixes if <EncodingType>url</EncodingType>.
Result<ListPage> ParseListObjectsV2(std::string_view xml);

// <CopyObjectResult><ETag>..</ETag></CopyObjectResult> -> ETag without quotes. CopyObject can
// fail after S3 already sent "200 OK", in which case the body is an <Error> instead.
Result<std::string> ParseCopyObjectResult(std::string_view xml);

// <InitiateMultipartUploadResult><UploadId>..</UploadId>...
Result<std::string> ParseInitiateMultipartUpload(std::string_view xml);

// <CompleteMultipartUploadResult><ETag>..</ETag>... -> ETag without quotes. Like CopyObject,
// CompleteMultipartUpload can report an error inside a "200 OK" response.
Result<std::string> ParseCompleteMultipartUpload(std::string_view xml);

// Body of CompleteMultipartUpload for parts 1..N with the given ETags.
std::string BuildCompleteMultipartUpload(const std::vector<std::string>& partEtags);

// <Error><Code>..</Code><Message>..</Message></Error>. nullopt if the body is not an S3 error.
std::optional<S3ErrorInfo> ParseS3Error(std::string_view xml);

}  // namespace bf::storage
