#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#include "quad_vert_spv.h"
#include "quad_frag_spv.h"

int main(void) {
    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "wls-wm-vk-smoke",
        .applicationVersion = VK_MAKE_VERSION(0, 20, 1),
        .apiVersion = VK_API_VERSION_1_2,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
    };

    VkInstance inst = VK_NULL_HANDLE;
    VkResult r = vkCreateInstance(&ici, NULL, &inst);
    if (r != VK_SUCCESS || inst == VK_NULL_HANDLE) {
        printf("[SKIP] Vulkan smoke test: vkCreateInstance unavailable (VkResult=%d)\n", (int)r);
        return 0;
    }

    uint32_t dev_cnt = 0;
    r = vkEnumeratePhysicalDevices(inst, &dev_cnt, NULL);
    if (r != VK_SUCCESS || dev_cnt == 0) {
        printf("[SKIP] Vulkan smoke test: no Vulkan/Lavapipe physical device available\n");
        vkDestroyInstance(inst, NULL);
        return 0;
    }

    VkPhysicalDevice *devs = calloc(dev_cnt, sizeof(*devs));
    assert(devs != NULL);
    assert(vkEnumeratePhysicalDevices(inst, &dev_cnt, devs) == VK_SUCCESS);

    /* Prefer CPU/Lavapipe device when running headless smoke if present, else first graphics device */
    VkPhysicalDevice chosen = VK_NULL_HANDLE;
    uint32_t gfx_family = UINT32_MAX;
    char chosen_name[256] = { 0 };
    for (uint32_t i = 0; i < dev_cnt; i++) {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(devs[i], &props);
        uint32_t qcnt = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qcnt, NULL);
        if (qcnt == 0) continue;
        VkQueueFamilyProperties *qps = calloc(qcnt, sizeof(*qps));
        assert(qps != NULL);
        vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qcnt, qps);
        uint32_t found_q = UINT32_MAX;
        for (uint32_t q = 0; q < qcnt; q++) {
            if (qps[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                found_q = q;
                break;
            }
        }
        free(qps);
        if (found_q == UINT32_MAX) continue;
        if (chosen == VK_NULL_HANDLE || props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) {
            chosen = devs[i];
            gfx_family = found_q;
            snprintf(chosen_name, sizeof(chosen_name), "%s", props.deviceName);
            if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) break;
        }
    }
    free(devs);

    if (chosen == VK_NULL_HANDLE || gfx_family == UINT32_MAX) {
        printf("[SKIP] Vulkan smoke test: no graphics queue family found\n");
        vkDestroyInstance(inst, NULL);
        return 0;
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = gfx_family,
        .queueCount = 1,
        .pQueuePriorities = &prio,
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
    };
    VkDevice dev = VK_NULL_HANDLE;
    r = vkCreateDevice(chosen, &dci, NULL, &dev);
    if (r != VK_SUCCESS || dev == VK_NULL_HANDLE) {
        printf("[SKIP] Vulkan smoke test: vkCreateDevice failed on '%s' (VkResult=%d)\n",
               chosen_name, (int)r);
        vkDestroyInstance(inst, NULL);
        return 0;
    }

    /* Validate embedded SPIR-V vertex & fragment shaders load cleanly on the Vulkan device */
    VkShaderModuleCreateInfo vsci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = quad_vert_spv_len,
        .pCode = (const uint32_t *)quad_vert_spv,
    };
    VkShaderModule vmod = VK_NULL_HANDLE;
    assert(vkCreateShaderModule(dev, &vsci, NULL, &vmod) == VK_SUCCESS);

    VkShaderModuleCreateInfo fsci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = quad_frag_spv_len,
        .pCode = (const uint32_t *)quad_frag_spv,
    };
    VkShaderModule fmod = VK_NULL_HANDLE;
    assert(vkCreateShaderModule(dev, &fsci, NULL, &fmod) == VK_SUCCESS);

    vkDestroyShaderModule(dev, fmod, NULL);
    vkDestroyShaderModule(dev, vmod, NULL);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);

    printf("[PASS] Vulkan headless smoke test passed on '%s' (SPIR-V shaders verified)\n",
           chosen_name);
    return 0;
}
