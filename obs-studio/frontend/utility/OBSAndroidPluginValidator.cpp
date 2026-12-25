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
	uint64_t entsize = 0;
};

constexpr uint32_t kPtLoad = 1u;
constexpr uint32_t kShtStrtab = 3u;
constexpr uint32_t kShtDynamic = 6u;
constexpr uint32_t kShtDynsym = 11u;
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

} // namespace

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
	std::error_code ec;

	if (!fs::is_directory(stagingDir, ec)) {
		out.error = "暂存目录不存在";
		return out;
	}

	/* Step 1: Verify archive layout & single entry .so (no arbitrary private .so in v1). */
	std::vector<fs::path> allSoFiles;
	for (const auto &entry : fs::recursive_directory_iterator(stagingDir, ec)) {
		if (ec) {
			out.error = "扫描暂存目录失败";
			return out;
		}
		if (entry.is_symlink(ec)) {
			out.error = "插件包禁止包含符号链接";
			return out;
		}
		if (entry.is_regular_file(ec) && entry.path().extension() == ".so")
			allSoFiles.push_back(entry.path());
	}

	if (allSoFiles.empty()) {
		out.error = "插件包中未找到 arm64-v8a .so 二进制文件（应位于 bin/arm64-v8a/<module>.so）";
		return out;
	}
	if (allSoFiles.size() > 1) {
		out.error = "v1 插件规范禁止携带额外私有 .so（检测到 " + std::to_string(allSoFiles.size()) +
			    " 个 .so 文件）；第三方依赖请静态链接并隐藏符号";
		return out;
	}

	const fs::path soPath = allSoFiles.front();
	const fs::path relSo = fs::relative(soPath, stagingDir, ec);
	const std::string relStr = relSo.generic_string();
	if (!startsWith(relStr, "bin/arm64-v8a/") || relStr.find('/', 14) != std::string::npos) {
		out.error = "入口二进制路径不规范（应为 bin/arm64-v8a/<module>.so，实际为 " + relStr + "）";
		return out;
	}

	const std::string moduleName = soPath.stem().string();
	if (!Store::isValidModuleName(moduleName)) {
		out.error = "无效的模块名 \"" + moduleName + "\"（仅允许字母/数字/连字符/下划线，且不能包含点号 '.'）";
		return out;
	}
	if (isReservedBundledModule(moduleName)) {
		out.error = "模块名 \"" + moduleName + "\" 与 OBS 内置插件冲突，禁止覆盖内置模块";
		return out;
	}

	const fs::path dataDir = stagingDir / "data";
	const fs::path manifestPath = dataDir / "manifest.json";
	if (!fs::is_regular_file(manifestPath, ec)) {
		out.error = "缺少必需的 data/manifest.json 元数据文件";
		return out;
	}

	/* Step 2: Parse and validate data/manifest.json. */
	std::ifstream mfs(manifestPath, std::ios::binary);
	if (!mfs.is_open()) {
		out.error = "无法读取 data/manifest.json";
		return out;
	}
	json manifest;
	try {
		manifest = json::parse(mfs);
	} catch (const std::exception &e) {
		out.error = std::string("data/manifest.json JSON 解析失败：") + e.what();
		return out;
	}
	if (!manifest.is_object() || !manifest.contains("android") || !manifest["android"].is_object()) {
		out.error = "data/manifest.json 缺少 \"android\" 节点";
		return out;
	}

	const json &androidMeta = manifest["android"];
	const std::string tier = androidMeta.value("tier", std::string());
	const std::string arch = androidMeta.value("arch", std::string());
	const uint32_t manifestAbi = androidMeta.value("abi_version", 0u);
	const uint32_t manifestNdk = androidMeta.value("ndk_major", 0u);
	const uint32_t manifestMinSdk = androidMeta.value("min_sdk", 0u);

	if (tier == "qt-ui") {
		out.error = "此插件声明为 Qt UI 插件（tier=qt-ui），当前 v1 仅支持纯 C 原生插件（tier=pure-c）";
		return out;
	}
	if (tier != "pure-c") {
		out.error = "不支持的插件类型 tier=\"" + tier + "\"（v1 仅支持 \"pure-c\"）";
		return out;
	}
	if (arch != "arm64-v8a") {
		out.error = "不支持的 CPU 架构 arch=\"" + arch + "\"（仅支持 arm64-v8a）";
		return out;
	}
	if (manifestAbi != options.host_abi_version) {
		out.error = "插件 ABI 版本不匹配：manifest 声明 ABI=" + std::to_string(manifestAbi) +
			    "，当前 OBS 宿主仅兼容 ABI=" + std::to_string(options.host_abi_version);
		return out;
	}
	if (manifestNdk != options.host_ndk_major) {
		out.error = "插件 NDK 主版本不匹配：manifest 声明 NDK r" + std::to_string(manifestNdk) +
			    "，当前宿主为 NDK r" + std::to_string(options.host_ndk_major);
		return out;
	}
	if (manifestMinSdk == 0 || manifestMinSdk > options.host_min_sdk) {
		out.error = "插件最低 Android SDK 要求过高（min_sdk=" + std::to_string(manifestMinSdk) +
			    "，宿主支持 <=" + std::to_string(options.host_min_sdk) + "）";
		return out;
	}

	/* Step 3: Read ELF binary and validate ELF64 / AArch64 / ET_DYN / 16 KB page alignment. */
	std::ifstream bfs(soPath, std::ios::binary | std::ios::ate);
	if (!bfs.is_open()) {
		out.error = "无法读取插件二进制文件";
		return out;
	}
	const std::streamsize fileSize = bfs.tellg();
	if (fileSize < 64 || fileSize > 64 * 1024 * 1024) {
		out.error = "插件 .so 文件大小异常";
		return out;
	}
	std::vector<uint8_t> elf(static_cast<size_t>(fileSize));
	bfs.seekg(0, std::ios::beg);
	if (!bfs.read(reinterpret_cast<char *>(elf.data()), fileSize)) {
		out.error = "读取插件 .so 内容失败";
		return out;
	}

	if (elf[0] != 0x7f || elf[1] != 'E' || elf[2] != 'L' || elf[3] != 'F') {
		out.error = "不是有效的 ELF 二进制文件";
		return out;
	}
	if (elf[4] != 2 || elf[5] != 1) {
		out.error = "必须为 64 位小端 ELF（ELF64 LSB）";
		return out;
	}
	const uint16_t eType = readU16LE(elf, 16);
	const uint16_t eMachine = readU16LE(elf, 18);
	if (eType != 3) {
		out.error = "插件必须编译为共享库（ET_DYN），当前 e_type=" + std::to_string(eType);
		return out;
	}
	if (eMachine != 183) {
		out.error = "CPU 架构不匹配（需要 AArch64 / EM_AARCH64=183，实际=" + std::to_string(eMachine) + "）";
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
		out.error = "ELF Program Header 表损坏";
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
		out.error = "ELF 缺少 PT_LOAD 段";
		return out;
	}
	if (minAlign < 16384u) {
		out.error = "插件未满足 16 KB 页对齐（p_align=" + std::to_string(minAlign) +
			    "），请使用 -Wl,-z,max-page-size=16384 重新编译";
		return out;
	}
	out.min_load_align = minAlign;

	if (shentsize < 64 || shnum == 0 || shnum > 4096 || shstrndx >= shnum ||
	    !readRangeOk(elf, shoff, static_cast<uint64_t>(shentsize) * shnum)) {
		out.error = "ELF Section Header 表损坏或缺失";
		return out;
	}

	std::vector<ElfSection> sections(shnum);
	for (uint16_t i = 0; i < shnum; ++i) {
		const size_t base = static_cast<size_t>(shoff + static_cast<uint64_t>(i) * shentsize);
		sections[i].type = readU32LE(elf, base + 4);
		sections[i].offset = readU64LE(elf, base + 24);
		sections[i].size = readU64LE(elf, base + 32);
		sections[i].link = readU32LE(elf, base + 40);
		sections[i].entsize = readU64LE(elf, base + 56);
	}
	const ElfSection &shstr = sections[shstrndx];
	if (!readRangeOk(elf, shstr.offset, shstr.size)) {
		out.error = "ELF .shstrtab 越界";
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
	for (const ElfSection &sec : sections) {
		if (sec.name == kAbiNoteSection)
			abiNoteSec = &sec;
		else if (sec.type == kShtDynamic)
			dynSec = &sec;
		else if (sec.type == kShtDynsym)
			dynsymSec = &sec;
	}

	if (!abiNoteSec || abiNoteSec->size < 12 + kAbiNoteNameSz + kAbiNoteDescSz ||
	    !readRangeOk(elf, abiNoteSec->offset, abiNoteSec->size)) {
		out.error = "插件缺少 .note.obs.android.abi 段（请使用 OBS for Android Plugin SDK 的 "
			    "OBS_DECLARE_ANDROID_PLUGIN_ABI() 重新编译）";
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
		out.error = ".note.obs.android.abi 段头格式无效";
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

	if (magic != kAbiNoteMagic || structVer != kAbiNoteStructVer) {
		out.error = ".note.obs.android.abi 魔数或结构版本无效";
		return out;
	}
	if (out.elf_tier == kTierQtUi) {
		out.error = "ELF ABI 段声明为 Qt UI 插件，当前 v1 仅支持纯 C 原生插件";
		return out;
	}
	if (out.elf_tier != kTierPureC) {
		out.error = "ELF ABI 段 tier=" + std::to_string(out.elf_tier) + " 不受支持";
		return out;
	}
	if (out.elf_abi_version != options.host_abi_version || out.elf_abi_version != manifestAbi) {
		out.error = "ELF ABI 版本不匹配（ELF=" + std::to_string(out.elf_abi_version) +
			    "，manifest=" + std::to_string(manifestAbi) +
			    "，宿主=" + std::to_string(options.host_abi_version) + "）";
		return out;
	}
	if (out.elf_ndk_major != options.host_ndk_major) {
		out.error = "ELF NDK 主版本不匹配（ELF=r" + std::to_string(out.elf_ndk_major) +
			    "，宿主=r" + std::to_string(options.host_ndk_major) + "）";
		return out;
	}
	if (out.elf_min_sdk == 0 || out.elf_min_sdk > options.host_min_sdk) {
		out.error = "ELF 声明 min_sdk=" + std::to_string(out.elf_min_sdk) + " 超出宿主支持范围";
		return out;
	}
	if (options.host_libobs_api_ver != 0 &&
	    (out.elf_libobs_api_ver & 0xFFFF0000u) > (options.host_libobs_api_ver & 0xFFFF0000u)) {
		out.error = "插件编译所用的 LIBOBS_API_VER 高于当前宿主版本";
		return out;
	}

	/* Step 5: Verify DT_NEEDED whitelist. */
	if (!dynSec || dynSec->link >= shnum || !readRangeOk(elf, dynSec->offset, dynSec->size)) {
		out.error = "ELF 缺少 .dynamic 段";
		return out;
	}
	const ElfSection &dynstr = sections[dynSec->link];
	if (dynstr.type != kShtStrtab || !readRangeOk(elf, dynstr.offset, dynstr.size)) {
		out.error = "ELF 缺少 .dynstr 段";
		return out;
	}
	const uint64_t dynEntSz = dynSec->entsize ? dynSec->entsize : 16u;
	if (dynEntSz < 16u) {
		out.error = "ELF .dynamic 表项大小无效";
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
			if (!OBSAndroidPluginContract::isAllowedDtNeeded(dep)) {
				out.error = "插件依赖了 v1 未放行的动态库：\"" + dep +
					    "\"（v1 禁止 Qt6 及私有 .so，请静态链接第三方库）";
				return out;
			}
		}
	}

	/* Step 6: Verify exported required symbols & UND symbol allowlist. */
	if (!dynsymSec || dynsymSec->link >= shnum || !readRangeOk(elf, dynsymSec->offset, dynsymSec->size)) {
		out.error = "ELF 缺少 .dynsym 符号表";
		return out;
	}
	const ElfSection &symStr = sections[dynsymSec->link];
	if (symStr.type != kShtStrtab || !readRangeOk(elf, symStr.offset, symStr.size)) {
		out.error = "ELF .dynsym 字符串表损坏";
		return out;
	}
	const uint64_t symEntSz = dynsymSec->entsize ? dynsymSec->entsize : 24u;
	if (symEntSz < 24u) {
		out.error = "ELF .dynsym 表项大小无效";
		return out;
	}

	std::set<std::string> exported;
	std::vector<std::string> forbiddenFrontendSyms;
	std::vector<std::string> missingHostSyms;

	for (uint64_t pos = 0; pos + 24u <= dynsymSec->size; pos += symEntSz) {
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
				if (!OBSAndroidPluginContract::isAllowedFrontendApiSymbol(sym))
					forbiddenFrontendSyms.push_back(sym);
			}
			if (options.host_symbol_exists &&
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
			out.error = std::string("插件缺少必需导出符号：") + req;
			return out;
		}
	}
	if (!forbiddenFrontendSyms.empty()) {
		out.error = "插件调用了 v1 未放行的 obs-frontend-api UI/桌面符号：" + forbiddenFrontendSyms.front();
		return out;
	}
	if (!missingHostSyms.empty()) {
		out.error = "宿主 APK 缺少插件所需的 OBS 符号：" + missingHostSyms.front();
		return out;
	}

	/* Compute binary SHA-256 to serve as immutable revision identifier. */
	Sha256 sha;
	sha.update(elf.data(), elf.size());
	const std::string binarySha256 = sha.finalHex();

	UserPluginRecord rec;
	rec.module = moduleName;
	rec.id = manifest.value("id", moduleName);
	rec.display_name = manifest.value("display_name", manifest.value("name", moduleName));
	if (rec.display_name.empty())
		rec.display_name = moduleName;
	rec.version = manifest.value("version", std::string("0.0.0"));
	rec.author = manifest.value("author", std::string());
	rec.description = manifest.value("description", std::string());
	if (manifest.contains("urls") && manifest["urls"].is_object())
		rec.repository_url = manifest["urls"].value("repository", std::string());
	rec.tier = tier;
	rec.abi_version = out.elf_abi_version;
	rec.ndk_major = out.elf_ndk_major;
	rec.min_sdk = out.elf_min_sdk;
	rec.revision = binarySha256.substr(0, 16);
	rec.package_sha256 = packageSha256;
	rec.binary_sha256 = binarySha256;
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
}

} // namespace OBSAndroidPlugin
