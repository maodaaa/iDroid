# ARM Mali Bifrost/Valhall support via Mesa PanVK (`mali_kbase`)

Unrooted Vulkan hardware acceleration for ARM Mali Bifrost and Valhall GPUs
(such as **MediaTek Helio G99 / G100 / Mali-G57 MC2**) whose vendor Vulkan driver
is below `metal2vulkan-runtime`'s Vulkan 1.3 floor (e.g. Vulkan 1.1.177).

## How it works

1. **Mesa PanVK (`libvulkan_panfrost.so`) via `libadrenotools`:**
   When the device's vendor driver is refused, `Gpu.java` probes `libvulkan_panfrost.so`
   (built from [`maodaaa/mali-panvk`](https://github.com/maodaaa/mali-panvk), Mesa 27 over stock
   `/dev/mali0` `mali_kbase`, pinned in `gpu/sources.lock`) with
   `PAN_I_WANT_A_BROKEN_VULKAN_DRIVER=1` and `M2V_SMALL_FLOOR=1`
   (512-thread compute workgroups and optional `shaderOutputLayer`; `shaderOutputViewportIndex`
   is already optional in `metal2vulkan`'s floor).
2. **Driver identity check (`gpu/host/vulkan_shim.c`):**
   When `IDROID_VULKAN_DRIVER_NAME=libvulkan_panfrost.so`, `vulkan_shim.c` verifies
   `VkPhysicalDeviceDriverProperties::driverID == VK_DRIVER_ID_MESA_PANVK` in `vkCreateDevice`
   so a silent `libadrenotools` fallback to the vendor driver cannot enter the phone's
   small-floor PanVK path.
3. **Zero-copy MediaTek `AHardwareBuffer` display (`gpu/host/display_out.hpp`):**
   When running on PanVK, `DisplayOut` allocates linear uncompressed `AImageReader` buffers
   (`GPU_FRAMEBUFFER | GPU_SAMPLED_IMAGE | CPU_READ_OFTEN`, without `COMPOSER_OVERLAY`) and
   waits on PanVK's acquire fence (`poll` with `EINTR` retry; timed-out frames are returned
   via `AImage_deleteAsync` without publishing) before handing the buffer to the app,
   avoiding black frames on MediaTek SurfaceFlinger while keeping hardware AFBC enabled on
   internal offscreen render targets.
4. **Runtime tuning (`app/src/dev/idroid/panel/Gpu.java`):**
   - Keeps refresh rate at 60 Hz only when running under `M2V_SMALL_FLOOR=1` (e.g. 2-core
     Mali-G57); GPUs that pass the standard floor keep native high refresh rates (e.g. 120 Hz).
   - Enables Mesa's size-bounded disk shader cache (`MESA_SHADER_CACHE_DIR`, 512 MiB).
   - Keeps Mesa's async submit thread (`MESA_VK_ENABLE_SUBMIT_THREAD=1`) and lowers the CSF
     completion safety poll fallback to 500 us (`PANVK_CSF_POLL_US=500`) for responsive frame
     pacing; CSF already exports real kernel KCPU `sync_file` fences
     (`BASE_KCPU_COMMAND_TYPE_CQS_WAIT_OPERATION` + `BASE_KCPU_COMMAND_TYPE_FENCE_SIGNAL`).
   - **Settings → Advanced Graphics → PanVK GPU Mode** (`Gpu.PanvkMode`):
     - **Fast (Coherent + Overlay)** *(default)*: sets `PANVK_DEBUG=no_wb_mmap` (avoids
       non-coherent `BASE_MEM_CACHED_CPU` write-back BOs that cause screen blinking and
       wallpaper tearing on MediaTek `mali_kbase`), `IDROID_PANVK_OVERLAY=1` (`COMPOSER_OVERLAY`
       zero-copy HWC scanout), and `IDROID_PANVK_ASYNC_FENCE=1` (direct CSF `sync_file` fence
       handoff to SurfaceFlinger).
     - **Fast + HSR**: adds `hsr_prepass` for Valhall hidden-surface removal on top of
       `no_wb_mmap`.
     - **Cached (Experimental)**: enables `PANVK_DEBUG=cached_before_coherent` with overlay and
       async fences for devices whose `WB_MMAP` CPU cache sync is flicker-free.
     - **Safe**: sets `PANVK_DEBUG=no_wb_mmap,noafbc`, disables overlay (`IDROID_PANVK_OVERLAY=0`),
       and polls the acquire fence on CPU (`IDROID_PANVK_ASYNC_FENCE=0`).

## Building

Follow the standard GPU build instructions in [gpu/README.md](../../gpu/README.md). On Linux,
`scripts/build-gpu.sh driver` (or `scripts/build-gpu.sh panvk`) builds `libvulkan_panfrost.so`
directly from the pinned `mali-panvk` fork in `gpu/sources.lock`:

```sh
scripts/gpu-sources.sh libadrenotools mesa mali-panvk
scripts/build-gpu.sh lib bundle host driver
scripts/build.sh && scripts/build-apk.sh
```

To use a prebuilt `libvulkan_panfrost.so` instead (or on non-Linux hosts), pass `PANVK` and
`PANVK_NOTICES`:

```sh
scripts/build-gpu.sh lib bundle host
PANVK=/path/to/libvulkan_panfrost.so PANVK_NOTICES=/path/to/NOTICE.txt \
    scripts/build-gpu.sh driver
scripts/build.sh && scripts/build-apk.sh
```
