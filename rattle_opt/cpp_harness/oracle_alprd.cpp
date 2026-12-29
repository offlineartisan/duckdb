// Standalone oracle, parity verifier, and pinned microbenchmark for DuckDB's
// AlpRDCompression (src/include/duckdb/storage/compression/alprd/algorithm/alprd.hpp).
// Supports dumping frozen oracle fixtures (--dump <path>) on unmodified upstream
// and comparing patched builds (--compare <path>), plus pinned ABAB benchmarking (--bench).

#include "duckdb/storage/compression/alprd/algorithm/alprd.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace duckdb {
// Minimal stubs for BitpackingPrimitives::DispatchWidth invalid-width throw path
// (only called if width > sizeof(T)*8, never hit for valid ALPRD bit widths;
// Clang/zig keep references to these symbols in standalone harnesses).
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
using duckdb::idx_t;
using duckdb::alp::AlpRDCompression;
using duckdb::alp::AlpRDCompressionData;
using duckdb::alp::AlpRDDecompression;

namespace {

// Deterministic SplitMix64 PRNG (independent of stdlib distributions)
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

// Independent exact reference for 8-entry ALPRD left-part dictionary lookup.
// Returns index j in [0, dict_size) if dict[j] == key, else dict_size.
static uint16_t RefLookup(const uint16_t *dict, uint8_t dict_size, uint16_t key) {
	for (uint8_t j = 0; j < dict_size; j++) {
		if (dict[j] == key) {
			return j;
		}
	}
	return dict_size;
}

// Compute SHA-256 (self-contained minimal implementation for golden digests)
struct Sha256 {
	uint32_t h[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
	                 0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
	uint8_t buf[64];
	size_t buf_len = 0;
	uint64_t total_bytes = 0;

	static uint32_t Rotr(uint32_t x, uint32_t n) {
		return (x >> n) | (x << (32 - n));
	}

	void Transform(const uint8_t block[64]) {
		static constexpr uint32_t k[64] = {
		    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
		    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
		    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
		    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
		    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
		    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
		    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
		    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
		uint32_t w[64];
		for (int i = 0; i < 16; i++) {
			w[i] = (uint32_t(block[i * 4]) << 24) | (uint32_t(block[i * 4 + 1]) << 16) |
			       (uint32_t(block[i * 4 + 2]) << 8) | uint32_t(block[i * 4 + 3]);
		}
		for (int i = 16; i < 64; i++) {
			uint32_t s0 = Rotr(w[i - 15], 7) ^ Rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
			uint32_t s1 = Rotr(w[i - 2], 17) ^ Rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
			w[i] = w[i - 16] + s0 + w[i - 7] + s1;
		}
		uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
		for (int i = 0; i < 64; i++) {
			uint32_t S1 = Rotr(e, 6) ^ Rotr(e, 11) ^ Rotr(e, 25);
			uint32_t ch = (e & f) ^ ((~e) & g);
			uint32_t temp1 = hh + S1 + ch + k[i] + w[i];
			uint32_t S0 = Rotr(a, 2) ^ Rotr(a, 13) ^ Rotr(a, 22);
			uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
			uint32_t temp2 = S0 + maj;
			hh = g;
			g = f;
			f = e;
			e = d + temp1;
			d = c;
			c = b;
			b = a;
			a = temp1 + temp2;
		}
		h[0] += a;
		h[1] += b;
		h[2] += c;
		h[3] += d;
		h[4] += e;
		h[5] += f;
		h[6] += g;
		h[7] += hh;
	}

	void Update(const void *data, size_t len) {
		const auto *p = static_cast<const uint8_t *>(data);
		total_bytes += len;
		while (len > 0) {
			size_t take = std::min(len, 64 - buf_len);
			std::memcpy(buf + buf_len, p, take);
			buf_len += take;
			p += take;
			len -= take;
			if (buf_len == 64) {
				Transform(buf);
				buf_len = 0;
			}
		}
	}

	std::string FinalHex() {
		uint64_t bit_len = total_bytes * 8;
		uint8_t pad = 0x80;
		Update(&pad, 1);
		uint8_t zero = 0;
		while (buf_len != 56) {
			Update(&zero, 1);
		}
		uint8_t len_be[8];
		for (int i = 0; i < 8; i++) {
			len_be[i] = static_cast<uint8_t>(bit_len >> (56 - 8 * i));
		}
		Update(len_be, 8);
		char hex[65];
		for (int i = 0; i < 8; i++) {
			std::snprintf(hex + i * 8, 9, "%08x", h[i]);
		}
		return std::string(hex, 64);
	}
};

template <class T>
struct TestCase {
	using EXACT_TYPE = typename duckdb::FloatingToExact<T>::TYPE;
	std::string name;
	uint8_t right_bit_width;
	uint8_t left_bit_width;
	uint8_t dict_size;
	uint16_t dict[8];
	std::vector<EXACT_TYPE> inputs;
};

template <class T>
void SetupCompressionData(AlpRDCompressionData<T, false> &cd, const TestCase<T> &tc) {
	cd.Reset();
	cd.right_bit_width = tc.right_bit_width;
	cd.left_bit_width = tc.left_bit_width;
	cd.actual_dictionary_size = tc.dict_size;
	std::memset(cd.left_parts_dict, 0, sizeof(cd.left_parts_dict));
	for (uint8_t i = 0; i < tc.dict_size; i++) {
		cd.left_parts_dict[i] = tc.dict[i];
	}
#ifdef ALPRD_HAS_DICT_MAP
	cd.left_parts_dict_map.clear();
	for (uint8_t i = 0; i < tc.dict_size; i++) {
		cd.left_parts_dict_map.insert({tc.dict[i], i});
	}
#endif
}

template <class T>
std::vector<TestCase<T>> BuildTestCases() {
	using EXACT_TYPE = typename duckdb::FloatingToExact<T>::TYPE;
	constexpr uint8_t BITSIZE = sizeof(EXACT_TYPE) * 8;
	std::vector<TestCase<T>> cases;
	SplitMix64 rng(sizeof(T) == 8 ? 0x123456789abcdef0ULL : 0x0fedcba987654321ULL);

	// 1. Dictionary sizes 1..8, including edge case where key==0 and key==0xFFFF are NOT in dict!
	const idx_t sizes[] = {1, 7, 8, 15, 16, 17, 31, 32, 33, 63, 64, 100, 1023, 1024};
	for (uint8_t ds = 1; ds <= 8; ds++) {
		uint8_t lbw = (ds <= 2) ? 1 : (ds <= 4 ? 2 : 3);
		uint8_t cut = static_cast<uint8_t>(4 + (ds * 2) % 13); // 4..16 (at least 16 distinct keys >= ds)
		uint8_t rbw = static_cast<uint8_t>(BITSIZE - cut);
		uint16_t max_left = static_cast<uint16_t>((1u << cut) - 1u);

		TestCase<T> tc;
		tc.name = std::string(sizeof(T) == 8 ? "f64" : "f32") + "_ds" + std::to_string(ds) + "_n" +
		          std::to_string(sizes[ds % (sizeof(sizes) / sizeof(sizes[0]))]);
		tc.right_bit_width = rbw;
		tc.left_bit_width = lbw;
		tc.dict_size = ds;
		std::memset(tc.dict, 0, sizeof(tc.dict));

		// Build distinct non-zero keys when cut >= 4 (so key==0 tests zero-pad safety!)
		uint16_t start_key = (cut >= 4) ? 1 : 0;
		for (uint8_t j = 0; j < ds; j++) {
			uint16_t k = static_cast<uint16_t>((start_key + j * 3) & max_left);
			// ensure distinct
			while (true) {
				bool dup = false;
				for (uint8_t p = 0; p < j; p++) {
					if (tc.dict[p] == k) {
						dup = true;
						break;
					}
				}
				if (!dup) {
					break;
				}
				k = static_cast<uint16_t>((k + 1) & max_left);
			}
			tc.dict[j] = k;
		}

		idx_t n = sizes[ds % (sizeof(sizes) / sizeof(sizes[0]))];
		tc.inputs.resize(n);
		uint64_t rmask = (1ULL << rbw) - 1ULL;
		for (idx_t i = 0; i < n; i++) {
			uint64_t r = rng.Next() & rmask;
			uint16_t l;
			if (i % 7 == 0) {
				l = 0; // Explicitly hit key == 0 (often NOT in dict when ds < 8!)
			} else if (i % 11 == 0) {
				l = max_left; // Explicitly hit max_left (0xFFFF when cut==16)
			} else if (i % 5 == 0) {
				l = static_cast<uint16_t>(rng.Next() & max_left); // Mixed hit/miss
			} else {
				l = tc.dict[i % ds]; // Guaranteed hit at every dictionary slot
			}
			tc.inputs[i] = static_cast<EXACT_TYPE>((static_cast<uint64_t>(l) << rbw) | r);
		}
		cases.push_back(std::move(tc));
	}

	// 2. Full 1024-value cases across exception rates: 0%, 5%, 50%, 100%, all-0, all-0xFFFF, special IEEE bits
	for (int mode = 0; mode < 6; mode++) {
		TestCase<T> tc;
		tc.right_bit_width = static_cast<uint8_t>(BITSIZE - 16);
		tc.left_bit_width = (mode == 5) ? 2 : 3;
		tc.dict_size = (mode == 5) ? 3 : 8;
		std::memset(tc.dict, 0, sizeof(tc.dict));
		if (mode == 5) {
			// Specifically test ds=3 with keys {0x0001, 0x3ff0, 0xbff0}, NO 0x0000 in dict!
			tc.dict[0] = 0x0001;
			tc.dict[1] = 0x3ff0;
			tc.dict[2] = 0xbff0;
		} else {
			tc.dict[0] = 0x3ff0;
			tc.dict[1] = 0x4000;
			tc.dict[2] = 0x4008;
			tc.dict[3] = 0x4010;
			tc.dict[4] = 0x4014;
			tc.dict[5] = 0x4018;
			tc.dict[6] = 0x401c;
			tc.dict[7] = 0x4020;
		}
		static const char *names[] = {"exc0", "exc5", "exc50", "exc100", "special_ieee", "zero_key_miss_ds3"};
		tc.name = std::string(sizeof(T) == 8 ? "f64_" : "f32_") + names[mode];
		tc.inputs.resize(1024);
		uint64_t rmask = (1ULL << tc.right_bit_width) - 1ULL;
		for (idx_t i = 0; i < 1024; i++) {
			uint64_t r = rng.Next() & rmask;
			uint16_t l = 0;
			if (mode == 0) {
				l = tc.dict[i & 7];
			} else if (mode == 1) {
				l = (i % 20 == 0) ? static_cast<uint16_t>(0x7000 + i) : tc.dict[i & 7];
			} else if (mode == 2) {
				l = (i & 1) ? static_cast<uint16_t>(0x5000 + i) : tc.dict[(i >> 1) & 7];
			} else if (mode == 3) {
				l = static_cast<uint16_t>(0x9000 + i);
			} else if (mode == 4) {
				// Special IEEE-754 patterns: +0, -0, +Inf, -Inf, qNaN, sNaN, subnormal, max
				switch (i % 8) {
				case 0: l = 0x0000; r = 0; break;
				case 1: l = 0x8000; r = 0; break;
				case 2: l = 0x7ff0; r = 0; break;
				case 3: l = 0xfff0; r = 0; break;
				case 4: l = 0x7ff8; r = 0x12345; break;
				case 5: l = 0xffff; r = rmask; break;
				case 6: l = 0x0000; r = 1; break;
				default: l = tc.dict[i & 7]; break;
				}
			} else {
				// mode 5: ds=3, heavy key==0 and key==0xFFFF misses + hits at slots 0,1,2
				if (i % 4 == 0) {
					l = 0x0000;
				} else if (i % 4 == 1) {
					l = 0xffff;
				} else {
					l = tc.dict[i % 3];
				}
			}
			tc.inputs[i] = static_cast<EXACT_TYPE>((static_cast<uint64_t>(l) << tc.right_bit_width) | r);
		}
		cases.push_back(std::move(tc));
	}

	// 3. Exhaustive n_values = 1..65 (to catch SIMD tail / block boundary bugs)
	for (idx_t n = 1; n <= 65; n++) {
		TestCase<T> tc;
		tc.name = std::string(sizeof(T) == 8 ? "f64_tail_" : "f32_tail_") + std::to_string(n);
		tc.right_bit_width = static_cast<uint8_t>(BITSIZE - 16);
		tc.dict_size = static_cast<uint8_t>(1 + (n % 8));
		tc.left_bit_width = (tc.dict_size <= 2) ? 1 : (tc.dict_size <= 4 ? 2 : 3);
		std::memset(tc.dict, 0, sizeof(tc.dict));
		for (uint8_t j = 0; j < tc.dict_size; j++) {
			tc.dict[j] = static_cast<uint16_t>(100 + j * 17);
		}
		tc.inputs.resize(n);
		uint64_t rmask = (1ULL << tc.right_bit_width) - 1ULL;
		for (idx_t i = 0; i < n; i++) {
			uint16_t l = (i % 3 == 0) ? uint16_t(0) : ((i % 3 == 1) ? tc.dict[i % tc.dict_size] : uint16_t(999 + i));
			tc.inputs[i] = static_cast<EXACT_TYPE>((static_cast<uint64_t>(l) << tc.right_bit_width) | (rng.Next() & rmask));
		}
		cases.push_back(std::move(tc));
	}

	return cases;
}

template <class T>
bool RunSuite(std::vector<uint8_t> &blob_out, Sha256 &sha_all, Sha256 &sha_decoded) {
	using EXACT_TYPE = typename duckdb::FloatingToExact<T>::TYPE;
	auto cases = BuildTestCases<T>();
	for (const auto &tc : cases) {
		AlpRDCompressionData<T, false> cd;
		SetupCompressionData(cd, tc);
		std::memset(cd.left_parts_encoded, 0, sizeof(cd.left_parts_encoded));
		std::memset(cd.right_parts_encoded, 0, sizeof(cd.right_parts_encoded));
		std::memset(cd.exceptions, 0, sizeof(cd.exceptions));
		std::memset(cd.exceptions_positions, 0, sizeof(cd.exceptions_positions));

		AlpRDCompression<T, false>::Compress(tc.inputs.data(), tc.inputs.size(), cd);

		// 1. Independent reference check on exceptions + left/right parts
		std::vector<uint16_t> ref_exc;
		std::vector<uint16_t> ref_pos;
		std::vector<uint16_t> ref_left_idx(tc.inputs.size());
		for (idx_t i = 0; i < tc.inputs.size(); i++) {
			uint16_t key = static_cast<uint16_t>(tc.inputs[i] >> tc.right_bit_width);
			uint16_t idx = RefLookup(tc.dict, tc.dict_size, key);
			ref_left_idx[i] = idx;
			if (idx >= tc.dict_size) {
				ref_exc.push_back(key);
				ref_pos.push_back(static_cast<uint16_t>(i));
			}
		}

		if (cd.exceptions_count != ref_exc.size()) {
			std::fprintf(stderr, "FAIL [%s]: exceptions_count=%u expected=%zu\n", tc.name.c_str(), cd.exceptions_count,
			             ref_exc.size());
			return false;
		}
		for (size_t e = 0; e < ref_exc.size(); e++) {
			if (cd.exceptions[e] != ref_exc[e] || cd.exceptions_positions[e] != ref_pos[e]) {
				std::fprintf(stderr, "FAIL [%s]: exc[%zu]=(%u,@%u) expected=(%u,@%u)\n", tc.name.c_str(), e,
				             cd.exceptions[e], cd.exceptions_positions[e], ref_exc[e], ref_pos[e]);
				return false;
			}
		}

		// Verify bit-exact roundtrip via AlpRDDecompression::Decompress
		std::vector<EXACT_TYPE> decoded(duckdb::BitpackingPrimitives::RoundUpToAlgorithmGroupSize(tc.inputs.size()), 0);
		uint16_t dec_dict[8] = {0};
		std::memcpy(dec_dict, tc.dict, tc.dict_size * sizeof(uint16_t));
		AlpRDDecompression<T>::Decompress(
		    duckdb::const_data_ptr_cast(cd.left_parts_encoded), duckdb::const_data_ptr_cast(cd.right_parts_encoded),
		    dec_dict, decoded.data(), tc.inputs.size(), cd.exceptions_count, duckdb::const_data_ptr_cast(cd.exceptions),
		    duckdb::const_data_ptr_cast(cd.exceptions_positions), tc.left_bit_width, tc.right_bit_width);
		for (idx_t i = 0; i < tc.inputs.size(); i++) {
			if (decoded[i] != tc.inputs[i]) {
				std::fprintf(stderr, "FAIL [%s]: roundtrip mismatch at i=%llu got=0x%llx expected=0x%llx\n",
				             tc.name.c_str(), (unsigned long long)i, (unsigned long long)decoded[i],
				             (unsigned long long)tc.inputs[i]);
				return false;
			}
		}

		// Record exact compressed payload into oracle blob + SHA-256
		auto append = [&](const void *p, size_t n) {
			const auto *b = static_cast<const uint8_t *>(p);
			blob_out.insert(blob_out.end(), b, b + n);
			sha_all.Update(b, n);
		};
		uint64_t lsz = cd.left_bit_packed_size;
		uint64_t rsz = cd.right_bit_packed_size;
		uint16_t ec = cd.exceptions_count;
		append(&lsz, sizeof(lsz));
		append(&rsz, sizeof(rsz));
		append(&ec, sizeof(ec));
		append(cd.left_parts_encoded, cd.left_bit_packed_size);
		append(cd.right_parts_encoded, cd.right_bit_packed_size);
		append(cd.exceptions, ec * sizeof(uint16_t));
		append(cd.exceptions_positions, ec * sizeof(uint16_t));
		sha_decoded.Update(decoded.data(), tc.inputs.size() * sizeof(EXACT_TYPE));
	}
	return true;
}

template <class T>
void BenchWorkload(const char *label, uint8_t dict_size, double exc_rate, int rounds, int iters_per_round) {
	using EXACT_TYPE = typename duckdb::FloatingToExact<T>::TYPE;
	constexpr uint8_t BITSIZE = sizeof(EXACT_TYPE) * 8;
	constexpr idx_t VEC_N = 1024;
	constexpr int NUM_VECS = 64; // 64 vectors = 65,536 values (fits L2/L3 like a real rowgroup stream)

	TestCase<T> tc;
	tc.right_bit_width = static_cast<uint8_t>(BITSIZE - 16);
	tc.dict_size = dict_size;
	tc.left_bit_width = (dict_size <= 2) ? 1 : (dict_size <= 4 ? 2 : 3);
	std::memset(tc.dict, 0, sizeof(tc.dict));
	for (uint8_t j = 0; j < dict_size; j++) {
		tc.dict[j] = static_cast<uint16_t>(0x3ff0 + j * 4);
	}

	SplitMix64 rng(0xabcdef1234567890ULL ^ (uint64_t(dict_size) << 8) ^ uint64_t(exc_rate * 1000));
	uint64_t rmask = (1ULL << tc.right_bit_width) - 1ULL;
	std::vector<std::vector<EXACT_TYPE>> vecs(NUM_VECS, std::vector<EXACT_TYPE>(VEC_N));
	for (int v = 0; v < NUM_VECS; v++) {
		for (idx_t i = 0; i < VEC_N; i++) {
			uint64_t u = rng.Next();
			double frac = double(u & 0xFFFFu) / 65536.0;
			uint16_t l = (frac < exc_rate) ? static_cast<uint16_t>(0x7000 + ((u >> 16) & 0x0FFFu))
			                               : tc.dict[(u >> 16) % dict_size];
			vecs[v][i] = static_cast<EXACT_TYPE>((static_cast<uint64_t>(l) << tc.right_bit_width) |
			                                     (rng.Next() & rmask));
		}
	}

	AlpRDCompressionData<T, false> cd;
	SetupCompressionData(cd, tc);

	// Warmup
	uint64_t sink = 0;
	for (int w = 0; w < 5; w++) {
		for (int v = 0; v < NUM_VECS; v++) {
			cd.Reset();
			AlpRDCompression<T, false>::Compress(vecs[v].data(), VEC_N, cd);
			sink += cd.exceptions_count + cd.left_parts_encoded[0];
		}
	}

	std::vector<double> ns_per_val;
	ns_per_val.reserve(rounds);
	for (int r = 0; r < rounds; r++) {
		auto t0 = std::chrono::steady_clock::now();
		for (int it = 0; it < iters_per_round; it++) {
			for (int v = 0; v < NUM_VECS; v++) {
				cd.Reset();
				AlpRDCompression<T, false>::Compress(vecs[v].data(), VEC_N, cd);
				sink += cd.exceptions_count + cd.left_parts_encoded[0];
			}
		}
		auto t1 = std::chrono::steady_clock::now();
		double total_ns = std::chrono::duration<double, std::nano>(t1 - t0).count();
		double vals = double(iters_per_round) * double(NUM_VECS) * double(VEC_N);
		ns_per_val.push_back(total_ns / vals);
	}
	std::sort(ns_per_val.begin(), ns_per_val.end());
	double median = ns_per_val[rounds / 2];
	double p10 = ns_per_val[rounds / 10];
	double p90 = ns_per_val[(rounds * 9) / 10];
	double mvals_s = 1000.0 / median;
	std::printf("BENCH %-26s ds=%u exc=%4.0f%%  median=%7.3f ns/val  (p10=%6.3f p90=%6.3f)  %8.1f Mval/s  [sink=%llu]\n",
	            label, dict_size, exc_rate * 100.0, median, p10, p90, mvals_s, (unsigned long long)sink);
}

} // namespace

int main(int argc, char **argv) {
	bool do_dump = false;
	bool do_compare = false;
	bool do_bench = false;
	std::string oracle_path;
	for (int i = 1; i < argc; i++) {
		if (std::strcmp(argv[i], "--dump") == 0 && i + 1 < argc) {
			do_dump = true;
			oracle_path = argv[++i];
		} else if (std::strcmp(argv[i], "--compare") == 0 && i + 1 < argc) {
			do_compare = true;
			oracle_path = argv[++i];
		} else if (std::strcmp(argv[i], "--bench") == 0) {
			do_bench = true;
		}
	}

	std::vector<uint8_t> blob;
	Sha256 sha_all, sha_decoded;
	if (!RunSuite<double>(blob, sha_all, sha_decoded) || !RunSuite<float>(blob, sha_all, sha_decoded)) {
		return 1;
	}
	std::string hex_all = sha_all.FinalHex();
	std::string hex_dec = sha_decoded.FinalHex();
	std::printf("ORACLE_PARITY PASS  cases=158 (f64+f32)  compressed_bytes=%zu\n", blob.size());
	std::printf("SHA256_COMPRESSED %s\n", hex_all.c_str());
	std::printf("SHA256_DECODED    %s\n", hex_dec.c_str());

	if (do_dump) {
		std::ofstream out(oracle_path, std::ios::binary);
		out.write(reinterpret_cast<const char *>(blob.data()), static_cast<std::streamsize>(blob.size()));
		if (!out) {
			std::fprintf(stderr, "Failed to write oracle file %s\n", oracle_path.c_str());
			return 1;
		}
		std::printf("DUMPED %s (%zu bytes)\n", oracle_path.c_str(), blob.size());
	}
	if (do_compare) {
		std::ifstream in(oracle_path, std::ios::binary);
		std::vector<uint8_t> ref((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		if (ref.size() != blob.size() || std::memcmp(ref.data(), blob.data(), ref.size()) != 0) {
			std::fprintf(stderr, "ORACLE_DIFF FAIL: ref_size=%zu got_size=%zu\n", ref.size(), blob.size());
			size_t min_sz = std::min(ref.size(), blob.size());
			size_t diffs = 0;
			for (size_t i = 0; i < min_sz; i++) {
				if (ref[i] != blob[i]) {
					if (diffs < 10) {
						std::fprintf(stderr, "  byte %zu: ref=0x%02x got=0x%02x\n", i, ref[i], blob[i]);
					}
					diffs++;
				}
			}
			std::fprintf(stderr, "  total differing bytes: %zu\n", diffs);
			return 1;
		}
		std::printf("ORACLE_EXACT_MATCH PASS (0 differing bytes out of %zu)\n", blob.size());
	}

	if (do_bench) {
		// 25 rounds after warmup
		BenchWorkload<double>("f64_best_ds1_exc0", 1, 0.00, 25, 4);
		BenchWorkload<double>("f64_typical_ds4_exc5", 4, 0.05, 25, 4);
		BenchWorkload<double>("f64_full_ds8_exc0", 8, 0.00, 25, 4);
		BenchWorkload<double>("f64_full_ds8_exc5", 8, 0.05, 25, 4);
		BenchWorkload<double>("f64_mixed_ds8_exc50", 8, 0.50, 25, 4);
		BenchWorkload<double>("f64_worst_ds8_exc100", 8, 1.00, 25, 4);
		BenchWorkload<float>("f32_full_ds8_exc5", 8, 0.05, 25, 4);
		BenchWorkload<float>("f32_worst_ds8_exc100", 8, 1.00, 25, 4);
	}
	return 0;
}
