#include "NanoPBHelper.h"

#include <stdlib.h>   // for malloc
#include <string.h>   // for strcpy, memcpy, strlen
#include <algorithm>  // for copy
#include <cstdint>    // for uint8_t
#include <limits>
#include <new>
#include <stdexcept>

#include "pb_encode.h"  // for pb_ostream_s, pb_encode, pb_get_encoded_size

static bool vectorWrite(pb_ostream_t* stream, const pb_byte_t* buf,
                        size_t count) {
  if (count == 0) return true;
  if (!buf || !stream || !stream->state) return false;
  auto* dest = reinterpret_cast<std::vector<uint8_t>*>(stream->state);
  try {
    dest->insert(dest->end(), buf, buf + count);
  } catch (...) {
    return false;
  }

  return true;
}

pb_ostream_t pb_ostream_from_vector(std::vector<uint8_t>& vec) {
  pb_ostream_t stream;

  stream.callback = &vectorWrite;
  stream.state = &vec;
  stream.max_size = 100000;
  stream.bytes_written = 0;

  return stream;
}

std::vector<uint8_t> pbEncode(const pb_msgdesc_t* fields,
                              const void* src_struct) {
  std::vector<uint8_t> vecData(0);
  pb_ostream_t stream = pb_ostream_from_vector(vecData);
  if (!pb_encode(&stream, fields, src_struct)) {
    const char* error = PB_GET_ERROR(&stream);
    throw std::runtime_error(error ? error : "Protobuf encoding failed");
  }

  return vecData;
}

void packString(char*& dst, const std::string& stringToPack) {
  if (stringToPack.size() == std::numeric_limits<size_t>::max())
    throw std::length_error("String is too large");
  char* copy = static_cast<char*>(malloc(stringToPack.size() + 1));
  if (!copy) throw std::bad_alloc();
  if (!stringToPack.empty())
    memcpy(copy, stringToPack.data(), stringToPack.size());
  copy[stringToPack.size()] = '\0';
  dst = copy;
}

pb_bytes_array_t* vectorToPbArray(const std::vector<uint8_t>& vectorToPack) {
  if (vectorToPack.size() > std::numeric_limits<pb_size_t>::max())
    throw std::length_error("Protobuf byte array is too large");
  auto size = static_cast<pb_size_t>(vectorToPack.size());
  auto result =
      static_cast<pb_bytes_array_t*>(malloc(PB_BYTES_ARRAY_T_ALLOCSIZE(size)));
  if (!result) throw std::bad_alloc();
  result->size = size;
  if (size != 0) memcpy(result->bytes, vectorToPack.data(), size);
  return result;
}

void pbPutString(const std::string& stringToPack, char* dst, size_t capacity) {
  if (!dst || capacity == 0 || stringToPack.size() >= capacity)
    throw std::length_error("Protobuf string exceeds its destination field");
  if (!stringToPack.empty())
    memcpy(dst, stringToPack.data(), stringToPack.size());
  dst[stringToPack.size()] = '\0';
}

void pbPutCharArray(const char* stringToPack, char* dst, size_t capacity) {
  if (!stringToPack || !dst || capacity == 0)
    throw std::invalid_argument("Invalid protobuf string destination");
  const size_t length = strlen(stringToPack);
  if (length >= capacity)
    throw std::length_error("Protobuf string exceeds its destination field");
  memcpy(dst, stringToPack, length + 1);
}

void pbPutBytes(const std::vector<uint8_t>& data, pb_bytes_array_t& dst,
                size_t capacity) {
  if (data.size() > capacity || data.size() > std::numeric_limits<pb_size_t>::max())
    throw std::length_error("Protobuf bytes exceed their destination field");
  dst.size = data.size();
  if (!data.empty()) std::copy(data.begin(), data.end(), dst.bytes);
}

std::vector<uint8_t> pbArrayToVector(pb_bytes_array_t* pbArray) {
  if (pbArray == nullptr || pbArray->size == 0) return {};
  return std::vector<uint8_t>(pbArray->bytes, pbArray->bytes + pbArray->size);
}

const char* pb_encode_to_string(const pb_msgdesc_t* fields, const void* data) {
  size_t len;
  if (!pb_get_encoded_size(&len, fields, data))
    throw std::runtime_error("Protobuf size calculation failed");
  if (len == std::numeric_limits<size_t>::max())
    throw std::length_error("Encoded protobuf is too large");
  auto* buf = static_cast<uint8_t*>(malloc(len + 1));
  if (!buf) throw std::bad_alloc();
  auto ostream = pb_ostream_from_buffer(buf, len);
  if (!pb_encode(&ostream, fields, data)) {
    free(buf);
    throw std::runtime_error("Protobuf encoding failed");
  }
  buf[len] = '\0';
  return reinterpret_cast<const char*>(buf);
}
