/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "OBSAndroidPluginValidator.hpp"

#include "OBSAndroidPluginAllowlist.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <set>
#include <sstream>

namespace OBSAndroidPlugin {

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

/* Compact public-domain / FIPS 180-4 SHA-256 for zero-dependency validation. */
class Sha256 {
public:
	Sha256() { reset(); }

	void reset()
	{
		state_ = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
			  0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
		bitlen_ = 0;
		datalen_ = 0;
	}

	void update(const uint8_t *data, size_t len)
	{
		for (size_t i = 0; i < len; ++i) {
			data_[datalen_++] = data[i];
			if (datalen_ == 64) {
				transform();
				bitlen_ += 512;
				datalen_ = 0;
			}
		}
	}

	std::string finalHex()
	{
		size_t i = datalen_;
		if (datalen_ < 56) {
			data_[i++] = 0x80;
			while (i < 56)
				data_[i++] = 0x00;
		} else {
			data_[i++] = 0x80;
			while (i < 64)
				data_[i++] = 0x00;
			transform();
			std::memset(data_.data(), 0, 56);
		}
		bitlen_ += static_cast<uint64_t>(datalen_) * 8u;
		for (int j = 0; j < 8; ++j)
			data_[63 - j] = static_cast<uint8_t>((bitlen_ >> (j * 8)) & 0xffu);
		transform();

		std::ostringstream oss;
		oss << std::hex << std::setfill('0');
		for (uint32_t w : state_)
			oss << std::setw(8) << w;
		return oss.str();
	}

private:
	static inline uint32_t rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }

	void transform()
	{
		static constexpr std::array<uint32_t, 64> k = {
			0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u,
			0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu,
			0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu,
			0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
			0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
			0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
			0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u,
			0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
			0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u,
			0xc67178f2u};
		uint32_t m[64];
		for (int i = 0; i < 16; ++i) {
			m[i] = (static_cast<uint32_t>(data_[i * 4]) << 24) |
			       (static_cast<uint32_t>(data_[i * 4 + 1]) << 16) |
			       (static_cast<uint32_t>(data_[i * 4 + 2]) << 8) |
			       static_cast<uint32_t>(data_[i * 4 + 3]);
		}
		for (int i = 16; i < 64; ++i) {
			uint32_t s0 = rotr(m[i - 15], 7) ^ rotr(m[i - 15], 18) ^ (m[i - 15] >> 3);
			uint32_t s1 = rotr(m[i - 2], 17) ^ rotr(m[i - 2], 19) ^ (m[i - 2] >> 10);
			m[i] = m[i - 16] + s0 + m[i - 7] + s1;
		}
		uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
		uint32_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];
		for (int i = 0; i < 64; ++i) {
			uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
			uint32_t ch = (e & f) ^ ((~e) & g);
			uint32_t temp1 = h + s1 + ch + k[i] + m[i];
			uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
			uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
			uint32_t temp2 = s0 + maj;
			h = g;
			g = f;
			f = e;
			e = d + temp1;
			d = c;
			c = b;
			b = a;
			a = temp1 + temp2;
		}
		state_[0] += a;
		state_[1] += b;
		state_[2] += c;
		state_[3] += d;
		state_[4] += e;
		state_[5] += f;
		state_[6] += g;
		state_[7] += h;
	}

	std::array<uint8_t, 64> data_{};
	std::array<uint32_t, 8> state_{};
	uint64_t bitlen_ = 0;
	size_t datalen_ = 0;
};

uint16_t readU16LE(const std::vector<uint8_t> &b, size_t off)
{
	return static_cast<uint16_t>(b[off] | (static_cast<uint16_t>(b[off + 1]) << 8));
}

uint32_t readU32LE(const std::vector<uint8_t> &b, size_t off)
{
	return static_cast<uint32_t>(b[off]) | (static_cast<uint32_t>(b[off + 1]) << 8) |
	       (static_cast<uint32_t>(b[off + 2]) << 16) | (static_cast<uint32_t>(b[off + 3]) << 24);
}

uint64_t readU64LE(const std::vector<uint8_t> &b, size_t off)
{
	return static_cast<uint64_t>(readU32LE(b, off)) | (static_cast<uint64_t>(readU32LE(b, off + 4)) << 32);
}

bool readRangeOk(const std::vector<uint8_t> &b, uint64_t off, uint64_t len)
{
	return off <= b.size() && len <= b.size() - off;
}

std::string readCString(const std::vector<uint8_t> &b, uint64_t strtabOff, uint64_t strtabSize, uint64_t idx)
{
	if (idx >= strtabSize || !readRangeOk(b, strtabOff, strtabSize))
		return {};
	const size_t start = static_cast<size_t>(strtabOff + idx);
	const size_t end = static_cast<size_t>(strtabOff + strtabSize);
	size_t p = start;
	while (p < end && b[p] != 0)
		++p;
	return std::string(reinterpret_cast<const char *>(b.data() + start), p - start);
}

struct ElfSection {
	std::string name;
	uint32_t type = 0;
	uint64_t offset = 0;
	uint64_t size = 0;
	uint32_t link = 0;
	uint32_t info = 0;
	uint64_t entsize = 0;
};

struct ElfVerNeedEntry {
	std::string library;
	std::string version;
};

constexpr uint32_t kPtLoad = 1u;
constexpr uint32_t kShtStrtab = 3u;
constexpr uint32_t kShtDynamic = 6u;
constexpr uint32_t kShtDynsym = 11u;
constexpr uint32_t kShtGnuVerneed = 0x6ffffffeu;
constexpr uint32_t kShtGnuVersym = 0x6fffffffu;
constexpr uint64_t kDtNull = 0u;
constexpr uint64_t kDtNeeded = 1u;
constexpr uint16_t kShnUndef = 0u;
constexpr uint8_t kStbGlobal = 1u;
constexpr uint8_t kStbWeak = 2u;

constexpr const char *kAbiNoteSection = ".note.obs.android.abi";
constexpr const char *kAbiNoteName = "OBS_ANDROID_ABI";
constexpr uint32_t kAbiNoteNameSz = 16u;
constexpr uint32_t kAbiNoteDescSz = 32u;
constexpr uint32_t kAbiNoteType = 0x4F425331u;
constexpr uint32_t kAbiNoteMagic = 0x41424F53u;
constexpr uint32_t kAbiNoteStructVer = 1u;
constexpr uint32_t kTierPureC = 1u;
constexpr uint32_t kTierQtUi = 2u;

bool startsWith(const std::string &s, const char *prefix)
{
	const size_t n = std::strlen(prefix);
	return s.size() >= n && s.compare(0, n, prefix) == 0;
}

bool readOptionalString(const json &obj, const char *key, size_t maxLen, std::string &outVal, std::string &errOut)
{
	auto it = obj.find(key);
	if (it == obj.end() || it->is_null())
		return true;
	if (!it->is_string()) {
		errOut = std::string("data/manifest.json field \"") + key + "\" must be a string";
		return false;
	}
	const std::string val = it->get<std::string>();
	if (val.size() > maxLen) {
		errOut = std::string("data/manifest.json field \"") + key + "\" exceeds maximum length";
		return false;
	}
	outVal = val;
	return true;
}

bool readRequiredString(const json &obj, const char *key, size_t maxLen, std::string &outVal, std::string &errOut)
{
	auto it = obj.find(key);
	if (it == obj.end() || !it->is_string()) {
		errOut = std::string("data/manifest.json is missing required string field \"") + key + "\"";
		return false;
	}
	const std::string val = it->get<std::string>();
	if (val.empty() || val.size() > maxLen) {
		errOut = std::string("data/manifest.json field \"") + key + "\" is empty or exceeds maximum length";
		return false;
	}
	outVal = val;
	return true;
}

bool readRequiredUint32(const json &obj, const char *key, uint32_t &outVal, std::string &errOut)
{
	auto it = obj.find(key);
	if (it == obj.end() || !it->is_number_unsigned()) {
		errOut = std::string("data/manifest.json is missing required unsigned integer field \"") + key + "\"";
		return false;
	}
	const uint64_t raw = it->get<uint64_t>();
	if (raw > UINT32_MAX) {
		errOut = std::string("data/manifest.json field \"") + key + "\" is out of uint32 range";
		return false;
	}
	outVal = static_cast<uint32_t>(raw);
	return true;
}

bool computeStagedContentSha256(const std::vector<uint8_t> &elfBytes, const fs::path &dataDir, std::string &hexOut,
				std::string &errOut)
{
	Sha256 sha;
	static constexpr char kBinTag[] = "OBS_ANDROID_PLUGIN_V1_BIN";
	sha.update(reinterpret_cast<const uint8_t *>(kBinTag), sizeof(kBinTag));
	const uint64_t binSz = static_cast<uint64_t>(elfBytes.size());
	uint8_t szBuf[8];
	for (int i = 0; i < 8; ++i)
		szBuf[i] = static_cast<uint8_t>((binSz >> (i * 8)) & 0xffu);
	sha.update(szBuf, sizeof(szBuf));
	sha.update(elfBytes.data(), elfBytes.size());

	std::error_code ec;
	std::vector<std::pair<std::string, fs::path>> dataFiles;
	for (const auto &entry : fs::recursive_directory_iterator(dataDir, ec)) {
		if (ec) {
			errOut = "Failed to traverse data/ while hashing plugin resources";
			return false;
		}
		if (entry.is_regular_file(ec)) {
			const std::string rel = fs::relative(entry.path(), dataDir, ec).generic_string();
			if (ec) {
				errOut = "Failed to compute relative resource path";
				return false;
			}
			dataFiles.emplace_back(rel, entry.path());
		}
	}
	std::sort(dataFiles.begin(), dataFiles.end(),
		  [](const auto &a, const auto &b) { return a.first < b.first; });

	std::array<uint8_t, 32768> buf{};
	for (const auto &[rel, path] : dataFiles) {
		static constexpr char kFileTag[] = "FILE";
		sha.update(reinterpret_cast<const uint8_t *>(kFileTag), sizeof(kFileTag));
		sha.update(reinterpret_cast<const uint8_t *>(rel.data()), rel.size() + 1);
		std::ifstream ifs(path, std::ios::binary | std::ios::ate);
		if (!ifs.is_open()) {
			errOut = "Failed to open resource file while hashing: " + rel;
			return false;
		}
		const uint64_t fsz = static_cast<uint64_t>(ifs.tellg());
		for (int i = 0; i < 8; ++i)
			szBuf[i] = static_cast<uint8_t>((fsz >> (i * 8)) & 0xffu);
		sha.update(szBuf, sizeof(szBuf));
		ifs.seekg(0, std::ios::beg);
		while (ifs.good()) {
			ifs.read(reinterpret_cast<char *>(buf.data()), static_cast<std::streamsize>(buf.size()));
			const std::streamsize n = ifs.gcount();
			if (n > 0)
				sha.update(buf.data(), static_cast<size_t>(n));
		}
		if (!ifs.eof() && ifs.fail()) {
			errOut = "Failed to read resource file while hashing: " + rel;
			return false;
		}
	}

	hexOut = sha.finalHex();
	return true;
}

bool endsWith(const std::string &s, const char *suffix)
{
	const size_t n = std::strlen(suffix);
	return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

bool parseElfVerneedMap(const std::vector<uint8_t> &elf, const std::vector<ElfSection> &sections,
			const ElfSection *verneedSec, std::map<uint16_t, ElfVerNeedEntry> &verMap, std::string &errOut)
{
	if (!verneedSec || verneedSec->size == 0)
		return true;
	if (verneedSec->link >= sections.size() || !readRangeOk(elf, verneedSec->offset, verneedSec->size)) {
		errOut = "Corrupted ELF .gnu.version_r section";
		return false;
	}
	const ElfSection &strSec = sections[verneedSec->link];
	if (strSec.type != kShtStrtab || !readRangeOk(elf, strSec.offset, strSec.size)) {
		errOut = "Corrupted ELF .gnu.version_r string table";
		return false;
	}

	uint64_t pos = 0;
	const uint32_t maxEntries = verneedSec->info ? verneedSec->info : 256u;
	for (uint32_t i = 0; i < maxEntries && pos + 16u <= verneedSec->size; ++i) {
		const size_t base = static_cast<size_t>(verneedSec->offset + pos);
		const uint16_t vnCnt = readU16LE(elf, base + 2);
		const uint32_t vnFile = readU32LE(elf, base + 4);
		const uint32_t vnAux = readU32LE(elf, base + 8);
		const uint32_t vnNext = readU32LE(elf, base + 12);
		const std::string libName = readCString(elf, strSec.offset, strSec.size, vnFile);

		uint64_t auxPos = pos + vnAux;
		for (uint16_t j = 0; j < vnCnt && auxPos + 16u <= verneedSec->size; ++j) {
			const size_t aBase = static_cast<size_t>(verneedSec->offset + auxPos);
			const uint16_t vnaOther = readU16LE(elf, aBase + 6) & 0x7fffu;
			const uint32_t vnaName = readU32LE(elf, aBase + 8);
			const uint32_t vnaNext = readU32LE(elf, aBase + 12);
			const std::string verName = readCString(elf, strSec.offset, strSec.size, vnaName);
			if (vnaOther >= 2u && !verName.empty()) {
				verMap[vnaOther] = ElfVerNeedEntry{libName, verName};
			}
			if (vnaNext == 0)
				break;
			auxPos += vnaNext;
		}
		if (vnNext == 0)
			break;
		pos += vnNext;
	}
	return true;
}

} // namespace

bool HostSymbolManifest::libraryHasSymbol(const std::string &lib, const std::string &sym) const
{
	auto it = libraries.find(lib);
	if (it == libraries.end())
		return false;
	return std::binary_search(it->second.begin(), it->second.end(), sym);
}

bool parseHostSymbolManifest(const std::string &text, HostSymbolManifest &out)
{
	out.qt_version.clear();
	out.libraries.clear();

	std::istringstream iss(text);
	std::string line;
	std::vector<std::string> *current = nullptr;
	while (std::getline(iss, line)) {
		if (!line.empty() && line.back() == '\r')
			line.pop_back();
		if (line.empty())
			continue;
		if (line[0] == '#') {
			const auto pos = line.find("qt=");
			if (pos != std::string::npos)
				out.qt_version = line.substr(pos + 3);
			continue;
		}
		if (line[0] == '@') {
			const std::string lib = line.substr(1);
			if (lib.empty())
				return false;
			current = &out.libraries[lib];
			continue;
		}
		if (!current)
			return false;
		current->push_back(std::move(line));
	}
	for (auto &[_, syms] : out.libraries) {
		if (!std::is_sorted(syms.begin(), syms.end()))
			std::sort(syms.begin(), syms.end());
	}
	return !out.libraries.empty();
}

bool computeFileSha256(const fs::path &path, std::string &hexOut)
{
	std::ifstream ifs(path, std::ios::binary);
	if (!ifs.is_open())
		return false;
	Sha256 sha;
	std::array<uint8_t, 32768> buf{};
	while (ifs.good()) {
		ifs.read(reinterpret_cast<char *>(buf.data()), static_cast<std::streamsize>(buf.size()));
		const std::streamsize n = ifs.gcount();
		if (n > 0)
			sha.update(buf.data(), static_cast<size_t>(n));
	}
	if (!ifs.eof() && ifs.fail())
		return false;
	hexOut = sha.finalHex();
	return true;
}

StagedPluginValidation validateStagedPackage(const fs::path &stagingDir, const std::string &packageSha256,
					     const ValidationOptions &options)
{
	StagedPluginValidation out;
	try {
	std::error_code ec;

	if (!fs::is_directory(stagingDir, ec)) {
		out.error = "Staging directory does not exist";
		return out;
	}

	/* Step 1: Verify archive layout & single entry .so (no arbitrary private .so in v1). */
	std::vector<fs::path> allSoFiles;
	for (const auto &entry : fs::recursive_directory_iterator(stagingDir, ec)) {
		if (ec) {
			out.error = "Failed to scan staging directory";
			return out;
		}
		if (entry.is_symlink(ec)) {
			out.error = "Plugin packages must not contain symbolic links";
			return out;
		}
		if (entry.is_regular_file(ec) && entry.path().extension() == ".so")
			allSoFiles.push_back(entry.path());
	}

	if (allSoFiles.empty()) {
		out.error = "No arm64-v8a .so binary found (expected bin/arm64-v8a/<module>.so)";
		return out;
	}
	if (allSoFiles.size() > 1) {
		out.error = "Extra private .so libraries are not allowed (found " +
			    std::to_string(allSoFiles.size()) +
			    " .so files); statically link third-party dependencies with hidden visibility";
		return out;
	}

	const fs::path soPath = allSoFiles.front();
	const fs::path relSo = fs::relative(soPath, stagingDir, ec);
	const std::string relStr = relSo.generic_string();
	if (!startsWith(relStr, "bin/arm64-v8a/") || relStr.find('/', 14) != std::string::npos) {
		out.error = "Invalid entry binary path (expected bin/arm64-v8a/<module>.so, got " + relStr + ")";
		return out;
	}

	const std::string moduleName = soPath.stem().string();
	if (!Store::isValidModuleName(moduleName)) {
		out.error = "Invalid module name \"" + moduleName +
			    "\" (only ASCII letters, digits, hyphens, and underscores are allowed; dots '.' are forbidden)";
		return out;
	}
	if (isReservedBundledModule(moduleName)) {
		out.error = "Module name \"" + moduleName + "\" conflicts with a bundled OBS plugin";
		return out;
	}

	const fs::path dataDir = stagingDir / "data";
	const fs::path manifestPath = dataDir / "manifest.json";
	if (!fs::is_regular_file(manifestPath, ec)) {
		out.error = "Missing required data/manifest.json metadata file";
		return out;
	}

	/* Step 2: Parse and validate data/manifest.json. */
	std::ifstream mfs(manifestPath, std::ios::binary);
	if (!mfs.is_open()) {
		out.error = "Failed to open data/manifest.json";
		return out;
	}
	json manifest;
	try {
		manifest = json::parse(mfs);
	} catch (const std::exception &e) {
		out.error = std::string("Failed to parse data/manifest.json: ") + e.what();
		return out;
	}
	if (!manifest.is_object() || !manifest.contains("android") || !manifest["android"].is_object()) {
		out.error = "data/manifest.json is missing the \"android\" object";
		return out;
	}

	const json &androidMeta = manifest["android"];
	std::string tier;
	std::string arch;
	uint32_t manifestAbi = 0;
	uint32_t manifestNdk = 0;
	uint32_t manifestMinSdk = 0;
	if (!readRequiredString(androidMeta, "tier", 32, tier, out.error) ||
	    !readRequiredString(androidMeta, "arch", 32, arch, out.error) ||
	    !readRequiredUint32(androidMeta, "abi_version", manifestAbi, out.error) ||
	    !readRequiredUint32(androidMeta, "ndk_major", manifestNdk, out.error) ||
	    !readRequiredUint32(androidMeta, "min_sdk", manifestMinSdk, out.error)) {
		return out;
	}

	std::string manifestId = moduleName;
	std::string manifestName;
	std::string manifestDisplayName;
	std::string manifestVersion = "0.0.0";
	std::string manifestAuthor;
	std::string manifestPorter;
	std::string manifestDesc;
	std::string manifestRepo;
	if (!readOptionalString(manifest, "id", 128, manifestId, out.error) ||
	    !readOptionalString(manifest, "name", 128, manifestName, out.error) ||
	    !readOptionalString(manifest, "display_name", 128, manifestDisplayName, out.error) ||
	    !readOptionalString(manifest, "version", 64, manifestVersion, out.error) ||
	    !readOptionalString(manifest, "author", 128, manifestAuthor, out.error) ||
	    !readOptionalString(manifest, "porter", 128, manifestPorter, out.error) ||
	    !readOptionalString(androidMeta, "porter", 128, manifestPorter, out.error) ||
	    !readOptionalString(manifest, "description", 1024, manifestDesc, out.error)) {
		return out;
	}
	if (manifestAuthor.empty()) {
		if (auto itAuthors = manifest.find("authors"); itAuthors != manifest.end() && itAuthors->is_array()) {
			for (const auto &entry : *itAuthors) {
				if (!entry.is_string())
					continue;
				const std::string a = entry.get<std::string>();
				if (a.empty())
					continue;
				if (!manifestAuthor.empty())
					manifestAuthor += ", ";
				manifestAuthor += a;
				if (manifestAuthor.size() >= 128) {
					manifestAuthor.resize(128);
					break;
				}
			}
		}
	}
	if (auto itUrls = manifest.find("urls"); itUrls != manifest.end() && !itUrls->is_null()) {
		if (!itUrls->is_object()) {
			out.error = "data/manifest.json field \"urls\" must be an object";
			return out;
		}
		if (!readOptionalString(*itUrls, "repository", 512, manifestRepo, out.error))
			return out;
	}

	std::string manifestQtVersionStr;
	uint32_t manifestQtVersion = 0;
	if (!readOptionalString(androidMeta, "qt_version", 32, manifestQtVersionStr, out.error))
		return out;

	const bool isQtUi = (tier == "qt-ui");
	if (tier != "pure-c" && !isQtUi) {
		out.error = "Unsupported plugin tier=\"" + tier + "\"";
		return out;
	}
	if (isQtUi) {
		if (options.host_qt_version == 0) {
			out.error = "Host does not support Qt UI plugins";
			return out;
		}
		if (!parseQtVersionString(manifestQtVersionStr, manifestQtVersion)) {
			out.error = "Qt UI plugin is missing a valid android.qt_version field";
			return out;
		}
		if (!isQtVersionCompatible(manifestQtVersion, options.host_qt_version)) {
			out.error = "Qt major.minor version mismatch: plugin requires Qt " + manifestQtVersionStr +
				    ", host has Qt " + formatQtVersion(options.host_qt_version);
			return out;
		}
	}
	if (arch != "arm64-v8a") {
		out.error = "Unsupported CPU architecture arch=\"" + arch + "\" (only arm64-v8a is supported)";
		return out;
	}
	if (manifestAbi != options.host_abi_version) {
		out.error = "Plugin ABI mismatch: manifest declares ABI=" + std::to_string(manifestAbi) +
			    ", host supports ABI=" + std::to_string(options.host_abi_version);
		return out;
	}
	if (manifestNdk != options.host_ndk_major) {
		out.error = "Plugin NDK major mismatch: manifest declares NDK r" + std::to_string(manifestNdk) +
			    ", host uses NDK r" + std::to_string(options.host_ndk_major);
		return out;
	}
	if (manifestMinSdk == 0 || manifestMinSdk > options.host_min_sdk) {
		out.error = "Plugin min_sdk=" + std::to_string(manifestMinSdk) +
			    " exceeds host supported range (<=" + std::to_string(options.host_min_sdk) + ")";
		return out;
	}

	/* Step 3: Read ELF binary and validate ELF64 / AArch64 / ET_DYN / 16 KB page alignment. */
	std::ifstream bfs(soPath, std::ios::binary | std::ios::ate);
	if (!bfs.is_open()) {
		out.error = "Failed to open plugin binary";
		return out;
	}
	const std::streamsize fileSize = bfs.tellg();
	if (fileSize < 64 || fileSize > 64 * 1024 * 1024) {
		out.error = "Invalid plugin .so file size";
		return out;
	}
	std::vector<uint8_t> elf(static_cast<size_t>(fileSize));
	bfs.seekg(0, std::ios::beg);
	if (!bfs.read(reinterpret_cast<char *>(elf.data()), fileSize)) {
		out.error = "Failed to read plugin .so binary";
		return out;
	}

	if (elf[0] != 0x7f || elf[1] != 'E' || elf[2] != 'L' || elf[3] != 'F') {
		out.error = "Not a valid ELF binary";
		return out;
	}
	if (elf[4] != 2 || elf[5] != 1) {
		out.error = "Binary must be 64-bit little-endian ELF (ELF64 LSB)";
		return out;
	}
	const uint16_t eType = readU16LE(elf, 16);
	const uint16_t eMachine = readU16LE(elf, 18);
	if (eType != 3) {
		out.error = "Plugin must be a shared library (ET_DYN), got e_type=" + std::to_string(eType);
		return out;
	}
	if (eMachine != 183) {
		out.error = "CPU architecture mismatch (expected EM_AARCH64=183, got " + std::to_string(eMachine) +
			    ")";
		return out;
	}

	const uint64_t phoff = readU64LE(elf, 32);
	const uint64_t shoff = readU64LE(elf, 40);
	const uint16_t phentsize = readU16LE(elf, 54);
	const uint16_t phnum = readU16LE(elf, 56);
	const uint16_t shentsize = readU16LE(elf, 58);
	const uint16_t shnum = readU16LE(elf, 60);
	const uint16_t shstrndx = readU16LE(elf, 62);

	if (phentsize < 56 || phnum == 0 || phnum > 256 ||
	    !readRangeOk(elf, phoff, static_cast<uint64_t>(phentsize) * phnum)) {
		out.error = "Corrupted ELF Program Header table";
		return out;
	}

	uint64_t minAlign = UINT64_MAX;
	for (uint16_t i = 0; i < phnum; ++i) {
		const size_t base = static_cast<size_t>(phoff + static_cast<uint64_t>(i) * phentsize);
		if (readU32LE(elf, base) == kPtLoad) {
			const uint64_t align = readU64LE(elf, base + 48);
			minAlign = std::min(minAlign, align);
		}
	}
	if (minAlign == UINT64_MAX) {
		out.error = "ELF binary has no PT_LOAD segments";
		return out;
	}
	if (minAlign < 16384u) {
		out.error = "Plugin is not 16 KB page-aligned (p_align=" + std::to_string(minAlign) +
			    "); rebuild with -Wl,-z,max-page-size=16384";
		return out;
	}
	out.min_load_align = minAlign;

	if (shentsize < 64 || shnum == 0 || shnum > 4096 || shstrndx >= shnum ||
	    !readRangeOk(elf, shoff, static_cast<uint64_t>(shentsize) * shnum)) {
		out.error = "Corrupted or missing ELF Section Header table";
		return out;
	}

	std::vector<ElfSection> sections(shnum);
	for (uint16_t i = 0; i < shnum; ++i) {
		const size_t base = static_cast<size_t>(shoff + static_cast<uint64_t>(i) * shentsize);
		sections[i].type = readU32LE(elf, base + 4);
		sections[i].offset = readU64LE(elf, base + 24);
		sections[i].size = readU64LE(elf, base + 32);
		sections[i].link = readU32LE(elf, base + 40);
		sections[i].info = readU32LE(elf, base + 44);
		sections[i].entsize = readU64LE(elf, base + 56);
	}
	const ElfSection &shstr = sections[shstrndx];
	if (!readRangeOk(elf, shstr.offset, shstr.size)) {
		out.error = "ELF .shstrtab is out of bounds";
		return out;
	}
	for (uint16_t i = 0; i < shnum; ++i) {
		const size_t base = static_cast<size_t>(shoff + static_cast<uint64_t>(i) * shentsize);
		const uint32_t nameIdx = readU32LE(elf, base);
		sections[i].name = readCString(elf, shstr.offset, shstr.size, nameIdx);
	}

	/* Step 4: Verify .note.obs.android.abi section. */
	const ElfSection *abiNoteSec = nullptr;
	const ElfSection *dynSec = nullptr;
	const ElfSection *dynsymSec = nullptr;
	const ElfSection *verneedSec = nullptr;
	const ElfSection *versymSec = nullptr;
	for (const ElfSection &sec : sections) {
		if (sec.name == kAbiNoteSection)
			abiNoteSec = &sec;
		else if (sec.type == kShtDynamic)
			dynSec = &sec;
		else if (sec.type == kShtDynsym)
			dynsymSec = &sec;
		else if (sec.type == kShtGnuVerneed)
			verneedSec = &sec;
		else if (sec.type == kShtGnuVersym)
			versymSec = &sec;
	}

	if (!abiNoteSec || abiNoteSec->size < 12 + kAbiNoteNameSz + kAbiNoteDescSz ||
	    !readRangeOk(elf, abiNoteSec->offset, abiNoteSec->size)) {
		out.error = "Missing .note.obs.android.abi section (rebuild using OBS_DECLARE_ANDROID_PLUGIN_ABI() "
			    "from the OBS for Android Plugin SDK)";
		return out;
	}

	const size_t nBase = static_cast<size_t>(abiNoteSec->offset);
	const uint32_t namesz = readU32LE(elf, nBase + 0);
	const uint32_t descsz = readU32LE(elf, nBase + 4);
	const uint32_t ntype = readU32LE(elf, nBase + 8);
	const std::string nname(reinterpret_cast<const char *>(elf.data() + nBase + 12), 15);
	const uint8_t nnameNul = elf[nBase + 12 + 15];
	if (namesz != kAbiNoteNameSz || descsz != kAbiNoteDescSz || ntype != kAbiNoteType ||
	    nname != kAbiNoteName || nnameNul != 0) {
		out.error = "Invalid .note.obs.android.abi header";
		return out;
	}

	const size_t dBase = nBase + 12 + kAbiNoteNameSz;
	const uint32_t magic = readU32LE(elf, dBase + 0);
	const uint32_t structVer = readU32LE(elf, dBase + 4);
	out.elf_abi_version = readU32LE(elf, dBase + 8);
	out.elf_tier = readU32LE(elf, dBase + 12);
	out.elf_ndk_major = readU32LE(elf, dBase + 16);
	out.elf_min_sdk = readU32LE(elf, dBase + 20);
	out.elf_libobs_api_ver = readU32LE(elf, dBase + 24);
	out.elf_qt_version = readU32LE(elf, dBase + 28);

	if (magic != kAbiNoteMagic || structVer != kAbiNoteStructVer) {
		out.error = "Invalid .note.obs.android.abi magic or struct version";
		return out;
	}
	const uint32_t expectedElfTier = isQtUi ? kTierQtUi : kTierPureC;
	if (out.elf_tier != expectedElfTier) {
		out.error = "ELF ABI note tier does not match data/manifest.json";
		return out;
	}
	if (isQtUi) {
		if (out.elf_qt_version != manifestQtVersion ||
		    !isQtVersionCompatible(out.elf_qt_version, options.host_qt_version)) {
			out.error = "ELF Qt version mismatch: plugin built with Qt " +
				    (out.elf_qt_version ? formatQtVersion(out.elf_qt_version) : std::string("unknown")) +
				    ", host has Qt " + formatQtVersion(options.host_qt_version);
			return out;
		}
	} else if (out.elf_qt_version != 0) {
		out.error = "Pure-C plugin ELF qt_version must be 0";
		return out;
	}
	if (out.elf_abi_version != options.host_abi_version || out.elf_abi_version != manifestAbi) {
		out.error = "ELF ABI version mismatch (ELF=" + std::to_string(out.elf_abi_version) +
			    ", manifest=" + std::to_string(manifestAbi) +
			    ", host=" + std::to_string(options.host_abi_version) + ")";
		return out;
	}
	if (out.elf_ndk_major != options.host_ndk_major) {
		out.error = "ELF NDK major mismatch (ELF=r" + std::to_string(out.elf_ndk_major) +
			    ", host=r" + std::to_string(options.host_ndk_major) + ")";
		return out;
	}
	if (out.elf_min_sdk == 0 || out.elf_min_sdk > options.host_min_sdk) {
		out.error = "ELF declares min_sdk=" + std::to_string(out.elf_min_sdk) +
			    " which exceeds host supported range";
		return out;
	}
	if (options.host_libobs_api_ver != 0 &&
	    (out.elf_libobs_api_ver & 0xFFFF0000u) > (options.host_libobs_api_ver & 0xFFFF0000u)) {
		out.error = "Plugin requires a newer LIBOBS_API_VER than this OBS build";
		return out;
	}

	/* Step 5: Verify DT_NEEDED whitelist. */
	if (!dynSec || dynSec->link >= shnum || !readRangeOk(elf, dynSec->offset, dynSec->size)) {
		out.error = "ELF is missing the .dynamic section";
		return out;
	}
	const ElfSection &dynstr = sections[dynSec->link];
	if (dynstr.type != kShtStrtab || !readRangeOk(elf, dynstr.offset, dynstr.size)) {
		out.error = "ELF is missing the .dynstr section";
		return out;
	}
	const uint64_t dynEntSz = dynSec->entsize ? dynSec->entsize : 16u;
	if (dynEntSz < 16u) {
		out.error = "Invalid ELF .dynamic entry size";
		return out;
	}
	for (uint64_t pos = 0; pos + 16u <= dynSec->size; pos += dynEntSz) {
		const size_t base = static_cast<size_t>(dynSec->offset + pos);
		const uint64_t tag = readU64LE(elf, base);
		const uint64_t val = readU64LE(elf, base + 8);
		if (tag == kDtNull)
			break;
		if (tag == kDtNeeded) {
			const std::string dep = readCString(elf, dynstr.offset, dynstr.size, val);
			out.dt_needed.push_back(dep);
			const bool allowed = isQtUi ? OBSAndroidPluginContract::isAllowedQtUiDtNeeded(dep)
						    : OBSAndroidPluginContract::isAllowedDtNeeded(dep);
			if (!allowed) {
				out.error = isQtUi
						    ? ("Disallowed shared library dependency: \"" + dep + "\"")
						    : ("Disallowed shared library dependency for pure-c tier: \"" + dep +
						       "\" (Qt6 and private .so libraries are forbidden; statically link third-party libraries)");
				return out;
			}
		}
	}

	/* Step 6: Verify ELF symbol versions (block Qt_6_PRIVATE_API), required exports,
	 * frontend allowlist, and static host symbol availability. */
	std::map<uint16_t, ElfVerNeedEntry> verneedMap;
	if (!parseElfVerneedMap(elf, sections, verneedSec, verneedMap, out.error))
		return out;
	for (const auto &[_, vn] : verneedMap) {
		if (vn.version == "Qt_6_PRIVATE_API" || endsWith(vn.version, "_PRIVATE_API")) {
			out.error = "Disallowed Qt private API symbol version: " + vn.version + " (from " +
				    vn.library + ")";
			return out;
		}
	}

	if (!dynsymSec || dynsymSec->link >= shnum || !readRangeOk(elf, dynsymSec->offset, dynsymSec->size)) {
		out.error = "ELF is missing the .dynsym symbol table";
		return out;
	}
	const ElfSection &symStr = sections[dynsymSec->link];
	if (symStr.type != kShtStrtab || !readRangeOk(elf, symStr.offset, symStr.size)) {
		out.error = "Corrupted ELF .dynsym string table";
		return out;
	}
	const uint64_t symEntSz = dynsymSec->entsize ? dynsymSec->entsize : 24u;
	if (symEntSz < 24u) {
		out.error = "Invalid ELF .dynsym entry size";
		return out;
	}

	const bool hasVersym = versymSec && readRangeOk(elf, versymSec->offset, versymSec->size);
	std::set<std::string> exported;
	std::vector<std::string> forbiddenFrontendSyms;
	std::vector<std::string> forbiddenPrivateSyms;
	std::vector<std::string> missingHostSyms;

	uint64_t symIdx = 0;
	for (uint64_t pos = 0; pos + 24u <= dynsymSec->size; pos += symEntSz, ++symIdx) {
		const size_t base = static_cast<size_t>(dynsymSec->offset + pos);
		const uint32_t stName = readU32LE(elf, base);
		const uint8_t stInfo = elf[base + 4];
		const uint16_t stShndx = readU16LE(elf, base + 6);
		const uint8_t bind = stInfo >> 4;
		if (stName == 0)
			continue;
		const std::string sym = readCString(elf, symStr.offset, symStr.size, stName);
		if (sym.empty())
			continue;

		if (stShndx != kShnUndef) {
			if (bind == kStbGlobal || bind == kStbWeak)
				exported.insert(sym);
		} else if (bind == kStbGlobal) {
			if (startsWith(sym, "obs_frontend_")) {
				const bool allowed = isQtUi
							     ? OBSAndroidPluginContract::isAllowedQtUiFrontendApiSymbol(sym)
							     : OBSAndroidPluginContract::isAllowedFrontendApiSymbol(sym);
				if (!allowed)
					forbiddenFrontendSyms.push_back(sym);
			}
			if (isQtUi && OBSAndroidPluginContract::isForbiddenQtPrivateSymbol(sym)) {
				forbiddenPrivateSyms.push_back(sym);
			}

			if (options.host_symbols && !options.host_symbols->empty()) {
				std::string verLib;
				if (hasVersym && (symIdx + 1) * 2u <= versymSec->size) {
					const uint16_t vIdx =
						readU16LE(elf, static_cast<size_t>(versymSec->offset + symIdx * 2u)) &
						0x7fffu;
					auto itVn = verneedMap.find(vIdx);
					if (itVn != verneedMap.end())
						verLib = itVn->second.library;
				}
				if (!verLib.empty() && OBSAndroidPluginContract::isHostManifestLibrary(verLib)) {
					if (!options.host_symbols->libraryHasSymbol(verLib, sym))
						missingHostSyms.push_back(sym + " (" + verLib + ")");
				} else if (startsWith(sym, "obs_frontend_")) {
					if (!options.host_symbols->libraryHasSymbol("libobs-frontend-api.so", sym))
						missingHostSyms.push_back(sym + " (libobs-frontend-api.so)");
				} else if (startsWith(sym, "obs_") || startsWith(sym, "gs_")) {
					if (!options.host_symbols->libraryHasSymbol("liblibobs.so", sym) &&
					    !options.host_symbols->libraryHasSymbol("libobs-frontend-api.so", sym))
						missingHostSyms.push_back(sym + " (liblibobs.so)");
				}
			} else if (options.host_symbol_exists &&
				   (startsWith(sym, "obs_") || startsWith(sym, "gs_"))) {
				if (!options.host_symbol_exists(sym))
					missingHostSyms.push_back(sym);
			}
		}
	}

	static constexpr const char *kRequiredExports[] = {
		"obs_module_load",
		"obs_module_set_pointer",
		"obs_module_ver",
		"obs_android_plugin_abi_version",
	};
	for (const char *req : kRequiredExports) {
		if (exported.count(req) == 0) {
			out.error = std::string("Missing required exported symbol: ") + req;
			return out;
		}
	}
	if (!forbiddenPrivateSyms.empty()) {
		out.error = "Plugin references forbidden Qt private symbol: " + forbiddenPrivateSyms.front();
		return out;
	}
	if (!forbiddenFrontendSyms.empty()) {
		out.error = "Plugin calls disallowed obs-frontend-api symbol: " + forbiddenFrontendSyms.front();
		return out;
	}
	if (!missingHostSyms.empty()) {
		out.error = "Host APK does not export required symbol: " + missingHostSyms.front();
		return out;
	}

	/* Compute both binary SHA-256 and full content SHA-256 (binary + manifest + all data files)
	 * so resource-only upgrades (same .so, updated shader/LUT/locale/manifest) ALWAYS produce a
	 * distinct immutable revision directory. */
	Sha256 sha;
	sha.update(elf.data(), elf.size());
	const std::string binarySha256 = sha.finalHex();

	std::string contentSha256;
	if (!computeStagedContentSha256(elf, dataDir, contentSha256, out.error))
		return out;

	UserPluginRecord rec;
	rec.module = moduleName;
	rec.id = manifestId.empty() ? moduleName : manifestId;
	rec.display_name = !manifestDisplayName.empty() ? manifestDisplayName
			   : !manifestName.empty()      ? manifestName
							: moduleName;
	rec.version = manifestVersion.empty() ? std::string("0.0.0") : manifestVersion;
	rec.author = manifestAuthor;
	rec.porter = manifestPorter;
	rec.description = manifestDesc;
	rec.repository_url = manifestRepo;
	rec.tier = tier;
	rec.qt_version = isQtUi ? formatQtVersion(out.elf_qt_version) : std::string();
	rec.abi_version = out.elf_abi_version;
	rec.ndk_major = out.elf_ndk_major;
	rec.min_sdk = out.elf_min_sdk;
	rec.revision = contentSha256.substr(0, 16);
	rec.package_sha256 = packageSha256;
	rec.binary_sha256 = binarySha256;
	rec.content_sha256 = contentSha256;
	rec.installed_at = static_cast<int64_t>(
		std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
			.count());
	rec.enabled = true;
	rec.source_label = "local";

	out.ok = true;
	out.record = std::move(rec);
	out.staged_binary = soPath;
	out.staged_data_dir = dataDir;
	return out;
	} catch (const std::exception &e) {
		out.ok = false;
		out.error = std::string("Exception while validating plugin package: ") + e.what();
		return out;
	}
}

} // namespace OBSAndroidPlugin
