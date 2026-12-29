// Direct C++ FFI parity and pinned multi-arm benchmark harness comparing
// DuckDB's AlpRDCompression against the proved Rattle shared library
// (`libduckdb_alprd_rattle.so`: `rattle-base` and `rattle-opt`).

#include "duckdb/storage/compression/alprd/algorithm/alprd.hpp"
#include "duckdb_alprd_rattle.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace duckdb {
void InternalException::Throw(const char *msg) {
	std::fprintf(stderr, "InternalException: %s\n", msg);
	std::abort();
}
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

using duckdb::AlpRDConstants;
using duckdb::BitpackingPrimitives;
using duckdb::data_ptr_cast;
using duckdb::idx_t;
using duckdb::alp::AlpRDCompression;
using duckdb::alp::AlpRDCompressionData;

namespace {

struct SplitMix64 {
	uint64_t state;
	explicit SplitMix64(uint64_t seed) : state(seed) {}
	uint64_t Next() {
		uint64_t z = (state += 0x9e3779b97f4a7c15ULL);
		z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
		z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
		return z ^ (z >> 31);
	}
};

template <class T>
void InitDict(AlpRDCompressionData<T, false> &cd, const uint16_t dict[8], uint8_t dict_size, uint8_t rbw, uint8_t lbw) {
	cd.Reset();
	cd.right_bit_width = rbw;
	cd.left_bit_width = lbw;
	cd.actual_dictionary_size = dict_size;
	std::memset(cd.left_parts_dict, 0, sizeof(cd.left_parts_dict));
	for (uint8_t j = 0; j < dict_size; j++) {
		cd.left_parts_dict[j] = dict[j];
	}
#ifdef ALPRD_HAS_DICT_MAP
	cd.left_parts_dict_map.clear();
	for (uint8_t j = 0; j < dict_size; j++) {
		cd.left_parts_dict_map.insert({dict[j], j});
	}
#endif
}

template <class T>
void CompressWithRattle(const typename duckdb::FloatingToExact<T>::TYPE *input_vector, idx_t n_values,
                        AlpRDCompressionData<T, false> &cd, bool use_opt) {
	uint64_t right_parts[AlpRDConstants::ALP_VECTOR_SIZE];
	uint16_t left_parts[AlpRDConstants::ALP_VECTOR_SIZE];
	size_t exc_cnt = 0;
	if constexpr (sizeof(T) == 8) {
		exc_cnt = use_opt ? duckdb_alprd_split_encode_u64_opt(
		                        input_vector, n_values, n_values, cd.right_bit_width, cd.left_parts_dict,
		                        cd.actual_dictionary_size, right_parts, AlpRDConstants::ALP_VECTOR_SIZE, left_parts,
		                        AlpRDConstants::ALP_VECTOR_SIZE, cd.exceptions, AlpRDConstants::ALP_VECTOR_SIZE,
		                        cd.exceptions_positions, AlpRDConstants::ALP_VECTOR_SIZE)
		                  : duckdb_alprd_split_encode_u64_base(
		                        input_vector, n_values, n_values, cd.right_bit_width, cd.left_parts_dict,
		                        cd.actual_dictionary_size, right_parts, AlpRDConstants::ALP_VECTOR_SIZE, left_parts,
		                        AlpRDConstants::ALP_VECTOR_SIZE, cd.exceptions, AlpRDConstants::ALP_VECTOR_SIZE,
		                        cd.exceptions_positions, AlpRDConstants::ALP_VECTOR_SIZE);
	} else {
		exc_cnt = use_opt ? duckdb_alprd_split_encode_u32_opt(
		                        input_vector, n_values, n_values, cd.right_bit_width, cd.left_parts_dict,
		                        cd.actual_dictionary_size, right_parts, AlpRDConstants::ALP_VECTOR_SIZE, left_parts,
		                        AlpRDConstants::ALP_VECTOR_SIZE, cd.exceptions, AlpRDConstants::ALP_VECTOR_SIZE,
		                        cd.exceptions_positions, AlpRDConstants::ALP_VECTOR_SIZE)
		                  : duckdb_alprd_split_encode_u32_base(
		                        input_vector, n_values, n_values, cd.right_bit_width, cd.left_parts_dict,
		                        cd.actual_dictionary_size, right_parts, AlpRDConstants::ALP_VECTOR_SIZE, left_parts,
		                        AlpRDConstants::ALP_VECTOR_SIZE, cd.exceptions, AlpRDConstants::ALP_VECTOR_SIZE,
		                        cd.exceptions_positions, AlpRDConstants::ALP_VECTOR_SIZE);
	}
	cd.exceptions_count = static_cast<uint16_t>(exc_cnt);
	auto right_bp = BitpackingPrimitives::GetRequiredSize(n_values, cd.right_bit_width);
	auto left_bp = BitpackingPrimitives::GetRequiredSize(n_values, cd.left_bit_width);
	BitpackingPrimitives::PackBuffer<uint16_t, false>(data_ptr_cast(cd.left_parts_encoded), left_parts, n_values,
	                                                  cd.left_bit_width);
	BitpackingPrimitives::PackBuffer<uint64_t, false>(data_ptr_cast(cd.right_parts_encoded), right_parts, n_values,
	                                                  cd.right_bit_width);
	cd.left_bit_packed_size = left_bp;
	cd.right_bit_packed_size = right_bp;
}

template <class T>
bool CheckParityType(const char *tag) {
	using EXACT_TYPE = typename duckdb::FloatingToExact<T>::TYPE;
	constexpr uint8_t BITSIZE = sizeof(EXACT_TYPE) * 8;
	SplitMix64 rng(sizeof(T) == 8 ? 0x2468ace013579bdfULL : 0xfdb975310eca8642ULL);

	// 1. Exhaustive single-key lookup across all 65536 uint16_t keys for dict_size = 0..8
	if constexpr (sizeof(T) == 8) {
		for (uint8_t ds = 0; ds <= 8; ds++) {
			uint16_t dict[8] = {0, 0, 0, 0, 0, 0, 0, 0};
			for (uint8_t j = 0; j < ds; j++) {
				dict[j] = static_cast<uint16_t>(1 + j * 7919);
			}
			for (uint32_t k = 0; k <= 0xFFFFu; k++) {
				uint16_t key = static_cast<uint16_t>(k);
				uint16_t b = duckdb_alprd_lookup_base(dict, ds, key);
				uint16_t o = duckdb_alprd_lookup_opt(dict, ds, key);
				if (b != o) {
					std::fprintf(stderr, "FAIL lookup ds=%u key=%u base=%u opt=%u\n", ds, key, b, o);
					return false;
				}
			}
		}
	}

	// 2. Full Compress parity: DuckDB vs rattle-base vs rattle-opt across sizes and dict_sizes
	const idx_t test_sizes[] = {1, 3, 7, 8, 15, 16, 17, 31, 32, 33, 63, 64, 65, 255, 513, 1023, 1024};
	for (uint8_t ds = 1; ds <= 8; ds++) {
		uint8_t lbw = (ds <= 2) ? 1 : (ds <= 4 ? 2 : 3);
		uint8_t rbw = static_cast<uint8_t>(BITSIZE - 16);
		uint16_t dict[8] = {0, 0, 0, 0, 0, 0, 0, 0};
		for (uint8_t j = 0; j < ds; j++) {
			dict[j] = static_cast<uint16_t>(0x100 + j * 0x111); // 0x0000 NOT in dict!
		}
		uint64_t rmask = (1ULL << rbw) - 1ULL;

		for (idx_t n : test_sizes) {
			std::vector<EXACT_TYPE> input(n);
			for (idx_t i = 0; i < n; i++) {
				uint16_t l;
				if (i % 6 == 0) {
					l = 0x0000;
				} else if (i % 13 == 0) {
					l = 0xffff;
				} else if (i % 4 == 0) {
					l = static_cast<uint16_t>(rng.Next() & 0xffffu);
				} else {
					l = dict[i % ds];
				}
				input[i] = static_cast<EXACT_TYPE>((static_cast<uint64_t>(l) << rbw) | (rng.Next() & rmask));
			}

			AlpRDCompressionData<T, false> cd_cpp, cd_rb, cd_ro;
			InitDict(cd_cpp, dict, ds, rbw, lbw);
			InitDict(cd_rb, dict, ds, rbw, lbw);
			InitDict(cd_ro, dict, ds, rbw, lbw);
			std::memset(cd_cpp.left_parts_encoded, 0, sizeof(cd_cpp.left_parts_encoded));
			std::memset(cd_cpp.right_parts_encoded, 0, sizeof(cd_cpp.right_parts_encoded));
			std::memset(cd_rb.left_parts_encoded, 0, sizeof(cd_rb.left_parts_encoded));
			std::memset(cd_rb.right_parts_encoded, 0, sizeof(cd_rb.right_parts_encoded));
			std::memset(cd_ro.left_parts_encoded, 0, sizeof(cd_ro.left_parts_encoded));
			std::memset(cd_ro.right_parts_encoded, 0, sizeof(cd_ro.right_parts_encoded));

			AlpRDCompression<T, false>::Compress(input.data(), n, cd_cpp);
			CompressWithRattle<T>(input.data(), n, cd_rb, false);
			CompressWithRattle<T>(input.data(), n, cd_ro, true);

			auto eq_cd = [&](const char *arm, const AlpRDCompressionData<T, false> &a,
			                 const AlpRDCompressionData<T, false> &b) -> bool {
				if (a.left_bit_packed_size != b.left_bit_packed_size ||
				    a.right_bit_packed_size != b.right_bit_packed_size || a.exceptions_count != b.exceptions_count) {
					std::fprintf(stderr, "FAIL [%s ds=%u n=%llu %s]: meta mismatch exc=%u vs %u\n", tag, ds,
					             (unsigned long long)n, arm, a.exceptions_count, b.exceptions_count);
					return false;
				}
				if (std::memcmp(a.left_parts_encoded, b.left_parts_encoded, a.left_bit_packed_size) != 0 ||
				    std::memcmp(a.right_parts_encoded, b.right_parts_encoded, a.right_bit_packed_size) != 0 ||
				    std::memcmp(a.exceptions, b.exceptions, a.exceptions_count * sizeof(uint16_t)) != 0 ||
				    std::memcmp(a.exceptions_positions, b.exceptions_positions, a.exceptions_count * sizeof(uint16_t)) !=
				        0) {
					std::fprintf(stderr, "FAIL [%s ds=%u n=%llu %s]: payload mismatch\n", tag, ds,
					             (unsigned long long)n, arm);
					return false;
				}
				return true;
			};

			if (!eq_cd("rattle-base", cd_cpp, cd_rb) || !eq_cd("rattle-opt", cd_cpp, cd_ro)) {
				return false;
			}
		}
	}
	return true;
}

template <class T>
void BenchMultiArm(const char *label, const char *cpp_arm_name, uint8_t dict_size, double exc_rate, int rounds) {
	using EXACT_TYPE = typename duckdb::FloatingToExact<T>::TYPE;
	constexpr uint8_t BITSIZE = sizeof(EXACT_TYPE) * 8;
	constexpr idx_t VEC_N = 1024;
	constexpr int NUM_VECS = 64;
	constexpr int ITERS = 4;

	uint8_t lbw = (dict_size <= 2) ? 1 : (dict_size <= 4 ? 2 : 3);
	uint8_t rbw = static_cast<uint8_t>(BITSIZE - 16);
	uint16_t dict[8] = {0, 0, 0, 0, 0, 0, 0, 0};
	for (uint8_t j = 0; j < dict_size; j++) {
		dict[j] = static_cast<uint16_t>(0x3ff0 + j * 4);
	}
	SplitMix64 rng(0xabcdef1234567890ULL ^ (uint64_t(dict_size) << 8) ^ uint64_t(exc_rate * 1000));
	uint64_t rmask = (1ULL << rbw) - 1ULL;
	std::vector<std::vector<EXACT_TYPE>> vecs(NUM_VECS, std::vector<EXACT_TYPE>(VEC_N));
	for (int v = 0; v < NUM_VECS; v++) {
		for (idx_t i = 0; i < VEC_N; i++) {
			uint64_t u = rng.Next();
			double frac = double(u & 0xFFFFu) / 65536.0;
			uint16_t l = (frac < exc_rate) ? static_cast<uint16_t>(0x7000 + ((u >> 16) & 0x0FFFu))
			                               : dict[(u >> 16) % dict_size];
			vecs[v][i] = static_cast<EXACT_TYPE>((static_cast<uint64_t>(l) << rbw) | (rng.Next() & rmask));
		}
	}

	AlpRDCompressionData<T, false> cd_cpp, cd_rb, cd_ro;
	InitDict(cd_cpp, dict, dict_size, rbw, lbw);
	InitDict(cd_rb, dict, dict_size, rbw, lbw);
	InitDict(cd_ro, dict, dict_size, rbw, lbw);

	uint64_t sink = 0;
	auto run_cpp = [&]() {
		auto t0 = std::chrono::steady_clock::now();
		for (int it = 0; it < ITERS; it++) {
			for (int v = 0; v < NUM_VECS; v++) {
				cd_cpp.Reset();
				AlpRDCompression<T, false>::Compress(vecs[v].data(), VEC_N, cd_cpp);
				sink += cd_cpp.exceptions_count + cd_cpp.left_parts_encoded[0];
			}
		}
		auto t1 = std::chrono::steady_clock::now();
		return std::chrono::duration<double, std::nano>(t1 - t0).count() / double(ITERS * NUM_VECS * VEC_N);
	};
	auto run_rb = [&]() {
		auto t0 = std::chrono::steady_clock::now();
		for (int it = 0; it < ITERS; it++) {
			for (int v = 0; v < NUM_VECS; v++) {
				cd_rb.Reset();
				CompressWithRattle<T>(vecs[v].data(), VEC_N, cd_rb, false);
				sink += cd_rb.exceptions_count + cd_rb.left_parts_encoded[0];
			}
		}
		auto t1 = std::chrono::steady_clock::now();
		return std::chrono::duration<double, std::nano>(t1 - t0).count() / double(ITERS * NUM_VECS * VEC_N);
	};
	auto run_ro = [&]() {
		auto t0 = std::chrono::steady_clock::now();
		for (int it = 0; it < ITERS; it++) {
			for (int v = 0; v < NUM_VECS; v++) {
				cd_ro.Reset();
				CompressWithRattle<T>(vecs[v].data(), VEC_N, cd_ro, true);
				sink += cd_ro.exceptions_count + cd_ro.left_parts_encoded[0];
			}
		}
		auto t1 = std::chrono::steady_clock::now();
		return std::chrono::duration<double, std::nano>(t1 - t0).count() / double(ITERS * NUM_VECS * VEC_N);
	};

	// Warmup
	for (int w = 0; w < 3; w++) {
		run_cpp();
		run_rb();
		run_ro();
	}

	std::vector<double> t_cpp, t_rb, t_ro;
	t_cpp.reserve(rounds);
	t_rb.reserve(rounds);
	t_ro.reserve(rounds);
	// Interleaved ABC / CBA rounds
	for (int r = 0; r < rounds; r++) {
		if (r % 2 == 0) {
			t_cpp.push_back(run_cpp());
			t_rb.push_back(run_rb());
			t_ro.push_back(run_ro());
		} else {
			t_ro.push_back(run_ro());
			t_rb.push_back(run_rb());
			t_cpp.push_back(run_cpp());
		}
	}
	auto med = [](std::vector<double> &v) {
		std::sort(v.begin(), v.end());
		return v[v.size() / 2];
	};
	double m_cpp = med(t_cpp);
	double m_rb = med(t_rb);
	double m_ro = med(t_ro);
	std::printf("MULTI %-24s  %-10s=%6.3f ns/val  rattle-base=%6.3f ns/val  rattle-opt=%6.3f ns/val  (opt/cpp=%5.2fx) [sink=%llu]\n",
	            label, cpp_arm_name, m_cpp, m_rb, m_ro, m_cpp / m_ro, (unsigned long long)sink);
}

} // namespace

int main(int argc, char **argv) {
	bool do_bench = false;
	const char *cpp_arm_name = "cpp";
	for (int i = 1; i < argc; i++) {
		if (std::strcmp(argv[i], "--bench") == 0) {
			do_bench = true;
		} else if (std::strcmp(argv[i], "--arm-name") == 0 && i + 1 < argc) {
			cpp_arm_name = argv[++i];
		}
	}

	if (!CheckParityType<double>("f64") || !CheckParityType<float>("f32")) {
		return 1;
	}
	std::printf("FFI_PARITY PASS (exhaustive 9*65536 single-key + 272 f64/f32 Compress cases: 0 diffs across cpp, rattle-base, rattle-opt)\n");

	if (do_bench) {
		BenchMultiArm<double>("f64_best_ds1_exc0", cpp_arm_name, 1, 0.00, 25);
		BenchMultiArm<double>("f64_typical_ds4_exc5", cpp_arm_name, 4, 0.05, 25);
		BenchMultiArm<double>("f64_full_ds8_exc0", cpp_arm_name, 8, 0.00, 25);
		BenchMultiArm<double>("f64_full_ds8_exc5", cpp_arm_name, 8, 0.05, 25);
		BenchMultiArm<double>("f64_mixed_ds8_exc50", cpp_arm_name, 8, 0.50, 25);
		BenchMultiArm<double>("f64_worst_ds8_exc100", cpp_arm_name, 8, 1.00, 25);
		BenchMultiArm<float>("f32_full_ds8_exc5", cpp_arm_name, 8, 0.05, 25);
		BenchMultiArm<float>("f32_worst_ds8_exc100", cpp_arm_name, 8, 1.00, 25);
	}
	return 0;
}
