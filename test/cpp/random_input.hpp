// Random inputs for the property tests. Fixed seed by default; JIRA_FUZZ_SEED=<n> reproduces a run,
// JIRA_FUZZ_SEED=random picks one, JIRA_FUZZ_ROUNDS scales the effort.
#pragma once

#include <algorithm>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

inline unsigned FuzzSeed() {
	static const unsigned seed = [] {
		auto env = std::getenv("JIRA_FUZZ_SEED");
		if (!env) {
			return 20261222u;
		}
		return std::string(env) == "random" ? std::random_device {}()
		                                    : static_cast<unsigned>(std::strtoul(env, nullptr, 10));
	}();
	return seed;
}

inline int FuzzRounds(int n) {
	auto env = std::getenv("JIRA_FUZZ_ROUNDS");
	return env ? n * std::max(1, std::atoi(env)) : n;
}

struct Rng {
	std::mt19937 gen {FuzzSeed()};

	int Int(int lo, int hi) {
		return std::uniform_int_distribution<int>(lo, hi)(gen);
	}
	template <class T>
	const T &Pick(const std::vector<T> &v) {
		return v[static_cast<size_t>(Int(0, static_cast<int>(v.size()) - 1))];
	}
	//! Up to max_len pieces, joined.
	std::string Text(const std::vector<std::string> &pieces, int max_len) {
		std::string s;
		for (int n = Int(0, max_len); n > 0; n--) {
			s += Pick(pieces);
		}
		return s;
	}
};
