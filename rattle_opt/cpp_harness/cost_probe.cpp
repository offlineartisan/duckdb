// Minimal linked probe to measure exact .text/.rodata/stack/symbol cost of
// AlpRDCompression::{FindBestDictionary, Compress} for double and float.
#include <algorithm>
#include "duckdb/storage/compression/alprd/algorithm/alprd.hpp"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace duckdb {
void InternalException::Throw(const char *msg) { std::abort(); }
void ThrowVectorIndexOutOfBounds(idx_t, idx_t) { std::abort(); }
Exception::~Exception() {}
Exception::Exception(ExceptionType, const string &message) : std::runtime_error(message) {}
InternalException::InternalException(const string &msg) : Exception(ExceptionType::INTERNAL, msg) {}
ExceptionFormatValue::ExceptionFormatValue(int64_t val)
    : type(ExceptionFormatValueType::FORMAT_VALUE_TYPE_INTEGER), dbl_val(0), int_val(val) {}
template <>
ExceptionFormatValue ExceptionFormatValue::CreateFormatValue(const uint64_t &value) {
	return ExceptionFormatValue(static_cast<int64_t>(value));
}
string Exception::ConstructMessageRecursive(const string &msg, std::vector<ExceptionFormatValue> &) {
	return msg;
}
} // namespace duckdb

using namespace duckdb;
using namespace duckdb::alp;

__attribute__((noinline)) uint64_t RunF64(const uint64_t *in, idx_t n, const vector<uint64_t> &sample) {
	AlpRDCompressionData<double, false> cd;
	AlpRDCompression<double, false>::FindBestDictionary(sample, cd);
	cd.Reset();
	AlpRDCompression<double, false>::Compress(in, n, cd);
	return cd.RequiredSpace() + cd.exceptions_count + cd.left_parts_encoded[0];
}

__attribute__((noinline)) uint64_t RunF32(const uint32_t *in, idx_t n, const vector<uint32_t> &sample) {
	AlpRDCompressionData<float, false> cd;
	AlpRDCompression<float, false>::FindBestDictionary(sample, cd);
	cd.Reset();
	AlpRDCompression<float, false>::Compress(in, n, cd);
	return cd.RequiredSpace() + cd.exceptions_count + cd.left_parts_encoded[0];
}

int main(int argc, char **argv) {
	vector<uint64_t> s64(128, 0x3ff0000000000000ULL + argc);
	vector<uint32_t> s32(128, 0x3f800000U + argc);
	uint64_t v64[1024] = {0};
	uint32_t v32[1024] = {0};
	return static_cast<int>((RunF64(v64, 1024, s64) ^ RunF32(v32, 1024, s32)) & 1);
}
