/******************************************************************************
    Copyright (C) 2023 by Lain Bailey <lain@obsproject.com>

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
******************************************************************************/

#include "system-info.hpp"

#include <graphics/graphics.h>
#include <obs.h>
#include <util/platform.h>

#include <dlfcn.h>
#include <sys/system_properties.h>
#include <sys/utsname.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <string>

using namespace std;

static string read_property(const char *key)
{
	char value[PROP_VALUE_MAX] = {};
	if (__system_property_get(key, value) <= 0) {
		return string();
	}

	return string(value);
}

static bool read_cpu_max_speed(uint32_t &speed_mhz)
{
	FILE *fp = fopen("/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq", "r");
	if (!fp) {
		return false;
	}

	unsigned int khz = 0;
	const bool parsed = (fscanf(fp, "%u", &khz) == 1) && (khz > 0);
	fclose(fp);

	if (!parsed) {
		return false;
	}

	speed_mhz = khz / 1000U;
	return true;
}

static bool query_vulkan_gpu_ids(uint32_t &vendor_id, uint32_t &device_id)
{
	void *lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
	if (!lib)
		return false;

	auto pfnGetInstanceProcAddr =
		reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
	if (!pfnGetInstanceProcAddr) {
		dlclose(lib);
		return false;
	}

	auto pfnCreateInstance =
		reinterpret_cast<PFN_vkCreateInstance>(pfnGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance"));
	if (!pfnCreateInstance) {
		dlclose(lib);
		return false;
	}

	VkApplicationInfo app_info{};
	app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	app_info.pApplicationName = "obs-studio";
	app_info.apiVersion = VK_API_VERSION_1_0;

	VkInstanceCreateInfo create_info{};
	create_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	create_info.pApplicationInfo = &app_info;

	VkInstance instance = VK_NULL_HANDLE;
	if (pfnCreateInstance(&create_info, nullptr, &instance) != VK_SUCCESS || instance == VK_NULL_HANDLE) {
		dlclose(lib);
		return false;
	}

	auto pfnDestroyInstance =
		reinterpret_cast<PFN_vkDestroyInstance>(pfnGetInstanceProcAddr(instance, "vkDestroyInstance"));
	auto pfnEnumeratePhysicalDevices = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(
		pfnGetInstanceProcAddr(instance, "vkEnumeratePhysicalDevices"));
	auto pfnGetPhysicalDeviceProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
		pfnGetInstanceProcAddr(instance, "vkGetPhysicalDeviceProperties"));

	bool found = false;
	if (pfnEnumeratePhysicalDevices && pfnGetPhysicalDeviceProperties) {
		uint32_t count = 0;
		if (pfnEnumeratePhysicalDevices(instance, &count, nullptr) == VK_SUCCESS && count > 0) {
			VkPhysicalDevice dev = VK_NULL_HANDLE;
			uint32_t one = 1;
			const VkResult res = pfnEnumeratePhysicalDevices(instance, &one, &dev);
			if ((res == VK_SUCCESS || res == VK_INCOMPLETE) && dev != VK_NULL_HANDLE) {
				VkPhysicalDeviceProperties props{};
				pfnGetPhysicalDeviceProperties(dev, &props);
				if (props.vendorID != 0) {
					vendor_id = props.vendorID;
					device_id = props.deviceID;
					found = true;
				}
			}
		}
	}

	if (pfnDestroyInstance)
		pfnDestroyInstance(instance, nullptr);
	dlclose(lib);
	return found;
}

static uint32_t infer_vendor_id_from_renderer(const string &renderer)
{
	string lower = renderer;
	std::transform(lower.begin(), lower.end(), lower.begin(),
		       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

	if (lower.find("adreno") != string::npos || lower.find("qualcomm") != string::npos)
		return 0x5143; /* Qualcomm */
	if (lower.find("mali") != string::npos || lower.find("immortalis") != string::npos ||
	    lower.find("arm") != string::npos)
		return 0x13B5; /* ARM */
	if (lower.find("powervr") != string::npos || lower.find("imagination") != string::npos)
		return 0x1010; /* Imagination Technologies */
	if (lower.find("xclipse") != string::npos || lower.find("amd") != string::npos ||
	    lower.find("radeon") != string::npos)
		return 0x1002; /* AMD / Samsung Xclipse */
	if (lower.find("nvidia") != string::npos || lower.find("tegra") != string::npos)
		return 0x10DE; /* NVIDIA */
	if (lower.find("intel") != string::npos)
		return 0x8086; /* Intel */
	if (lower.find("maleoon") != string::npos || lower.find("huawei") != string::npos)
		return 0x19E5; /* Huawei */
	if (lower.find("videocore") != string::npos || lower.find("broadcom") != string::npos)
		return 0x14E4; /* Broadcom */
	if (lower.find("swiftshader") != string::npos || lower.find("google") != string::npos)
		return 0x1AE0; /* Google */
	return 0;
}

void system_info(GoLiveApi::Capabilities &capabilities)
{
	/* Populate real GLES GPU renderer and driver version from the active libobs graphics context,
	 * and query authoritative PCI/Khronos vendor_id & device_id via libvulkan (with renderer fallback).
	 * Memory fields remain 0 ("unknown") because GLES has no portable VRAM/shared-memory query. */
	obs_enter_graphics();
	const char *renderer = gs_get_renderer();
	const char *driver = gs_get_driver_version();
	string gpu_model = (renderer && *renderer) ? string(renderer) : string();
	string driver_ver = (driver && *driver) ? string(driver) : string();
	obs_leave_graphics();

	if (!gpu_model.empty()) {
		uint32_t vendor_id = 0;
		uint32_t device_id = 0;
		if (!query_vulkan_gpu_ids(vendor_id, device_id))
			vendor_id = infer_vendor_id_from_renderer(gpu_model);

		GoLiveApi::Gpu gpu{};
		gpu.model = std::move(gpu_model);
		gpu.vendor_id = vendor_id;
		gpu.device_id = device_id;
		gpu.dedicated_video_memory = 0;
		gpu.shared_system_memory = 0;
		if (!driver_ver.empty())
			gpu.driver_version = std::move(driver_ver);
		capabilities.gpu = std::vector<GoLiveApi::Gpu>{std::move(gpu)};
	}

	auto &cpu_data = capabilities.cpu;
	cpu_data.physical_cores = os_get_physical_cores();
	cpu_data.logical_cores = os_get_logical_cores();

	string cpu_name = read_property("ro.hardware");
	if (cpu_name.empty()) {
		cpu_name = read_property("ro.board.platform");
	}
	if (cpu_name.empty()) {
		cpu_name = "Unknown";
	}
	cpu_data.name = cpu_name;

	uint32_t cpu_freq;
	if (read_cpu_max_speed(cpu_freq)) {
		cpu_data.speed = cpu_freq;
	}

	auto &memory_data = capabilities.memory;
	memory_data.total = os_get_sys_total_size();
	memory_data.free = os_get_sys_free_size();

	auto &system_data = capabilities.system;
	system_data.name = "Android";
	system_data.release = read_property("ro.build.version.release");
	system_data.revision = read_property("ro.build.version.incremental");

	if (const string sdk = read_property("ro.build.version.sdk"); !sdk.empty()) {
		system_data.build = stoi(sdk);
	}

	struct utsname utsinfo;
	if (uname(&utsinfo) == 0) {
		/* 与 Linux 版同一套判定：机器名里有 "64" 就是 64 位，有 "aarch" 就是 ARM。 */
		system_data.bits = strstr(utsinfo.machine, "64") ? 64 : 32;
		system_data.arm = strstr(utsinfo.machine, "aarch") ? true : false;

		system_data.version = utsinfo.sysname;
		system_data.version.append(" ");
		system_data.version.append(utsinfo.release);
		system_data.version.append(" ");
		system_data.version.append(utsinfo.version);
	} else {
		system_data.bits = 0;
		system_data.arm = false;
		system_data.version = "unknown";
	}

	/* 注意：Houdini（x86_64 设备上跑 arm64 包）这里会报 false ——
	 * os_get_emulation_status() 在 platform-nix.c:390 是个恒返回 false 的占位实现，
	 * 真值只有 Windows 版有。MuMu 上验 arm64 ABI 时别把这个字段当证据。 */
	system_data.armEmulation = os_get_emulation_status();
}
