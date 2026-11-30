/*
 *
 * Copyright (C) 2026 Peter Rekdal Khan-Sunde
 *
 * This file is part of Nvtop.
 *
 * Nvtop is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * Nvtop is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with nvtop.  If not, see <http://www.gnu.org/licenses/>.
 *
 */

// NVIDIA Tegra (Jetson) integrated GPUs driven by nvgpu, the out-of-tree
// driver of Linux for Tegra. These GPUs are platform devices: there is no PCI
// device, no NVML and no DRM fdinfo, so everything is read from sysfs.
//
// Written against a Jetson AGX Xavier (Tegra194, GPU gv11b) on L4T R35, kernel
// 5.10. The files used, relative to the GPU platform device found through
// /sys/bus/platform/drivers/gk20a:
//   load                      busy time of the GPU, 0 to 1000 (per mille)
//   devfreq/<dev>/cur_freq    GPU clock in Hz
//   devfreq/<dev>/max_freq    highest GPU clock the devfreq policy allows, in Hz
// and from the rest of the system:
//   the thermal zone of type GPU-therm       temperature and trip points, m°C
//   the hwmon devices pwmfan and pwm_tach    PWM duty and speed of the fan
//   /proc/meminfo                            the RAM, which the GPU shares
//   /sys/kernel/debug/nvmap/iovmm/clients    nvmap memory per process (root)
//
// What is not reported, because Tegra does not expose it:
//   - the GPU utilization of each process;
//   - a utilization of the video engines (NVENC, NVDEC, VIC): they only have a
//     clock frequency, which is not a utilization;
//   - the power: the INA3221 monitor has a GPU rail on Xavier, but the rail
//     names and values could not be checked when this was written.

#include "nvtop/common.h"
#include "nvtop/extract_gpuinfo_common.h"

#include <ctype.h>
#include <dirent.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TEGRA_GK20A_DRIVER_DIR "/sys/bus/platform/drivers/gk20a"
#define TEGRA_THERMAL_CLASS_DIR "/sys/class/thermal"
#define TEGRA_HWMON_CLASS_DIR "/sys/class/hwmon"
#define TEGRA_NVMAP_CLIENTS "/sys/kernel/debug/nvmap/iovmm/clients"
#define TEGRA_GPU_THERMAL_ZONE "GPU-therm"
#define TEGRA_FAN_PWM_HWMON "pwmfan"
#define TEGRA_FAN_TACH_HWMON "pwm_tach"
#define TEGRA_PATH_MAX 512
#define TEGRA_LOAD_MAX 1000
#define TEGRA_PWM_MAX 255

struct gpu_info_tegra {
  struct gpu_info base;
  char device_path[TEGRA_PATH_MAX];  // /sys/bus/platform/drivers/gk20a/<address>.<chip>
  char devfreq_path[TEGRA_PATH_MAX]; // <device_path>/devfreq/<address>.<chip>, empty when absent
  char thermal_path[TEGRA_PATH_MAX]; // /sys/class/thermal/thermal_zoneN, empty when absent
  char fan_pwm_path[TEGRA_PATH_MAX]; // /sys/class/hwmon/hwmonN of the PWM fan, empty when absent
  char fan_rpm_path[TEGRA_PATH_MAX]; // /sys/class/hwmon/hwmonN of the fan tachometer, empty when absent
  char chip[32];                     // GPU chip name of nvgpu, e.g. gv11b
};

static bool gpuinfo_tegra_init(void);
static void gpuinfo_tegra_shutdown(void);
static const char *gpuinfo_tegra_last_error_string(void);
static bool gpuinfo_tegra_get_device_handles(struct list_head *devices, unsigned *count);
static void gpuinfo_tegra_populate_static_info(struct gpu_info *_gpu_info);
static void gpuinfo_tegra_refresh_dynamic_info(struct gpu_info *_gpu_info);
static void gpuinfo_tegra_get_running_processes(struct gpu_info *_gpu_info);

struct gpu_vendor gpu_vendor_tegra = {
    .init = gpuinfo_tegra_init,
    .shutdown = gpuinfo_tegra_shutdown,
    .last_error_string = gpuinfo_tegra_last_error_string,
    .get_device_handles = gpuinfo_tegra_get_device_handles,
    .populate_static_info = gpuinfo_tegra_populate_static_info,
    .refresh_dynamic_info = gpuinfo_tegra_refresh_dynamic_info,
    .refresh_running_processes = gpuinfo_tegra_get_running_processes,
    .name = "Tegra",
};

static unsigned tegra_gpu_count;
static struct gpu_info_tegra *gpu_infos;

__attribute__((constructor)) static void init_extract_gpuinfo_tegra(void) { register_gpu_vendor(&gpu_vendor_tegra); }

// Marketing names of the chips this backend was checked on. Other nvgpu chips
// are shown by their chip name only.
static const struct {
  const char *chip;
  const char *name;
} tegra_chip_names[] = {
    {"gv11b", "NVIDIA Tegra Xavier (gv11b)"},
};

// Builds a path, false when it does not fit.
__attribute__((format(printf, 3, 4))) static bool tegra_path(char *path, size_t size, const char *format, ...) {
  va_list args;
  va_start(args, format);
  int written = vsnprintf(path, size, format, args);
  va_end(args);
  if (written < 0 || (size_t)written >= size) {
    if (size)
      path[0] = '\0';
    return false;
  }
  return true;
}

static bool tegra_read_ull(const char *directory, const char *file, unsigned long long *value) {
  char path[TEGRA_PATH_MAX];
  if (!directory[0] || !tegra_path(path, sizeof(path), "%s/%s", directory, file))
    return false;
  FILE *fp = fopen(path, "r");
  if (!fp)
    return false;
  bool ok = fscanf(fp, "%llu", value) == 1;
  fclose(fp);
  return ok;
}

// First line of a file, without its end of line.
static bool tegra_read_line(const char *directory, const char *file, char *line, size_t size) {
  char path[TEGRA_PATH_MAX];
  if (!directory[0] || !tegra_path(path, sizeof(path), "%s/%s", directory, file))
    return false;
  FILE *fp = fopen(path, "r");
  if (!fp)
    return false;
  bool ok = fgets(line, size, fp) != NULL;
  fclose(fp);
  if (ok)
    line[strcspn(line, "\n")] = '\0';
  return ok;
}

// Finds the entry of a class directory (thermal zone, hwmon device) whose
// attribute has the expected content, e.g. the thermal zone of type GPU-therm.
static bool tegra_find_class_entry(const char *class_dir, const char *entry_prefix, const char *attribute,
                                   const char *expected, char *found, size_t found_size) {
  found[0] = '\0';
  DIR *dir = opendir(class_dir);
  if (!dir)
    return false;
  struct dirent *entry;
  while ((entry = readdir(dir))) {
    if (strncmp(entry->d_name, entry_prefix, strlen(entry_prefix)))
      continue;
    char path[TEGRA_PATH_MAX], content[64];
    if (!tegra_path(path, sizeof(path), "%s/%s", class_dir, entry->d_name) ||
        !tegra_read_line(path, attribute, content, sizeof(content)) || strcmp(content, expected))
      continue;
    tegra_path(found, found_size, "%s", path);
    break;
  }
  closedir(dir);
  return found[0] != '\0';
}

// The GPU devices are the entries of the driver directory that have the load
// file of nvgpu. The other entries (bind, module, uevent...) do not.
static bool tegra_is_gpu_device(const char *name, char *device_path, size_t size) {
  char load_path[TEGRA_PATH_MAX];
  return name[0] != '.' && tegra_path(device_path, size, "%s/%s", TEGRA_GK20A_DRIVER_DIR, name) &&
         tegra_path(load_path, sizeof(load_path), "%s/load", device_path) && access(load_path, R_OK) == 0;
}

// The chip name is the device tree compatible of the GPU without its vendor,
// e.g. OF_COMPATIBLE_0=nvidia,gv11b in the uevent file of the device.
static void tegra_read_chip(struct gpu_info_tegra *gpu_info) {
  static const char compatible_key[] = "OF_COMPATIBLE_0=";
  char path[TEGRA_PATH_MAX], line[128];
  gpu_info->chip[0] = '\0';
  if (!tegra_path(path, sizeof(path), "%s/uevent", gpu_info->device_path))
    return;
  FILE *fp = fopen(path, "r");
  if (!fp)
    return;
  while (fgets(line, sizeof(line), fp)) {
    if (strncmp(line, compatible_key, sizeof(compatible_key) - 1))
      continue;
    line[strcspn(line, "\n")] = '\0';
    const char *compatible = line + sizeof(compatible_key) - 1;
    const char *comma = strchr(compatible, ',');
    snprintf(gpu_info->chip, sizeof(gpu_info->chip), "%.*s", (int)sizeof(gpu_info->chip) - 1,
             comma ? comma + 1 : compatible);
    break;
  }
  fclose(fp);
}

// nvgpu registers one devfreq device, named like the GPU device, under it.
static void tegra_find_devfreq(struct gpu_info_tegra *gpu_info) {
  char devfreq_dir[TEGRA_PATH_MAX];
  gpu_info->devfreq_path[0] = '\0';
  if (!tegra_path(devfreq_dir, sizeof(devfreq_dir), "%s/devfreq", gpu_info->device_path))
    return;
  DIR *dir = opendir(devfreq_dir);
  if (!dir)
    return;
  struct dirent *entry;
  while ((entry = readdir(dir))) {
    unsigned long long frequency;
    char path[TEGRA_PATH_MAX];
    if (entry->d_name[0] == '.' || !tegra_path(path, sizeof(path), "%s/%s", devfreq_dir, entry->d_name) ||
        !tegra_read_ull(path, "cur_freq", &frequency))
      continue;
    tegra_path(gpu_info->devfreq_path, sizeof(gpu_info->devfreq_path), "%s", path);
    break;
  }
  closedir(dir);
}

bool gpuinfo_tegra_init(void) { return access(TEGRA_GK20A_DRIVER_DIR, F_OK) == 0; }

void gpuinfo_tegra_shutdown(void) {
  free(gpu_infos);
  gpu_infos = NULL;
  tegra_gpu_count = 0;
}

const char *gpuinfo_tegra_last_error_string(void) { return "Err"; }

bool gpuinfo_tegra_get_device_handles(struct list_head *devices, unsigned *count) {
  *count = 0;
  DIR *dir = opendir(TEGRA_GK20A_DRIVER_DIR);
  if (!dir)
    return false;

  struct dirent *entry;
  char device_path[TEGRA_PATH_MAX];
  unsigned num_devices = 0;
  while ((entry = readdir(dir))) {
    if (tegra_is_gpu_device(entry->d_name, device_path, sizeof(device_path)))
      num_devices++;
  }
  if (!num_devices) {
    closedir(dir);
    return true;
  }

  gpu_infos = calloc(num_devices, sizeof(*gpu_infos));
  if (!gpu_infos) {
    closedir(dir);
    return false;
  }

  rewinddir(dir);
  while (tegra_gpu_count < num_devices && (entry = readdir(dir))) {
    if (!tegra_is_gpu_device(entry->d_name, device_path, sizeof(device_path)))
      continue;
    struct gpu_info_tegra *gpu_info = &gpu_infos[tegra_gpu_count++];
    gpu_info->base.vendor = &gpu_vendor_tegra;
    snprintf(gpu_info->device_path, sizeof(gpu_info->device_path), "%s", device_path);
    tegra_read_chip(gpu_info);
    tegra_find_devfreq(gpu_info);
    // The SoC has one GPU temperature sensor and the module one fan.
    tegra_find_class_entry(TEGRA_THERMAL_CLASS_DIR, "thermal_zone", "type", TEGRA_GPU_THERMAL_ZONE,
                           gpu_info->thermal_path, sizeof(gpu_info->thermal_path));
    tegra_find_class_entry(TEGRA_HWMON_CLASS_DIR, "hwmon", "name", TEGRA_FAN_PWM_HWMON, gpu_info->fan_pwm_path,
                           sizeof(gpu_info->fan_pwm_path));
    tegra_find_class_entry(TEGRA_HWMON_CLASS_DIR, "hwmon", "name", TEGRA_FAN_TACH_HWMON, gpu_info->fan_rpm_path,
                           sizeof(gpu_info->fan_rpm_path));
    list_add_tail(&gpu_info->base.list, devices);
  }
  closedir(dir);

  *count = tegra_gpu_count;
  return true;
}

void gpuinfo_tegra_populate_static_info(struct gpu_info *_gpu_info) {
  struct gpu_info_tegra *gpu_info = container_of(_gpu_info, struct gpu_info_tegra, base);
  struct gpuinfo_static_info *static_info = &gpu_info->base.static_info;

  static_info->integrated_graphics = true;
  // The video engines are separate from each other, and none reports a utilization.
  static_info->encode_decode_shared = false;
  // The GPU has no memory of its own: it allocates from the RAM of the system.
  static_info->memory_shared_with_host = true;
  RESET_ALL(static_info->valid);

  const char *name = NULL;
  for (size_t i = 0; i < sizeof(tegra_chip_names) / sizeof(tegra_chip_names[0]); ++i) {
    if (!strcmp(gpu_info->chip, tegra_chip_names[i].chip))
      name = tegra_chip_names[i].name;
  }
  if (name)
    snprintf(static_info->device_name, sizeof(static_info->device_name), "%s", name);
  else if (gpu_info->chip[0])
    snprintf(static_info->device_name, sizeof(static_info->device_name), "NVIDIA Tegra (%s)", gpu_info->chip);
  else
    snprintf(static_info->device_name, sizeof(static_info->device_name), "NVIDIA Tegra");
  SET_VALID(gpuinfo_device_name_valid, static_info->valid);

  // Trip points of the GPU thermal zone, in millidegrees Celsius, rounded down:
  // the passive one is where the kernel starts throttling, the critical one
  // where it shuts the system down.
  for (unsigned trip = 0; gpu_info->thermal_path[0]; ++trip) {
    char file[64], type[32];
    unsigned long long millidegrees;
    snprintf(file, sizeof(file), "trip_point_%u_type", trip);
    if (!tegra_read_line(gpu_info->thermal_path, file, type, sizeof(type)))
      break;
    snprintf(file, sizeof(file), "trip_point_%u_temp", trip);
    if (!tegra_read_ull(gpu_info->thermal_path, file, &millidegrees))
      continue;
    if (!strcmp(type, "critical") && !GPUINFO_STATIC_FIELD_VALID(static_info, temperature_shutdown_threshold))
      SET_GPUINFO_STATIC(static_info, temperature_shutdown_threshold, (unsigned)(millidegrees / 1000));
    else if (!strcmp(type, "passive") && !GPUINFO_STATIC_FIELD_VALID(static_info, temperature_slowdown_threshold))
      SET_GPUINFO_STATIC(static_info, temperature_slowdown_threshold, (unsigned)(millidegrees / 1000));
  }
}

void gpuinfo_tegra_refresh_dynamic_info(struct gpu_info *_gpu_info) {
  struct gpu_info_tegra *gpu_info = container_of(_gpu_info, struct gpu_info_tegra, base);
  struct gpuinfo_dynamic_info *dynamic_info = &gpu_info->base.dynamic_info;
  unsigned long long value;

  RESET_ALL(dynamic_info->valid);

  // Busy time of the whole GPU as nvgpu measures it, in per mille. It is the
  // only utilization there is, so the processes have nothing to add to it.
  gpu_info->base.gpu_util_rate_measured = false;
  if (tegra_read_ull(gpu_info->device_path, "load", &value) && value <= TEGRA_LOAD_MAX) {
    SET_GPUINFO_DYNAMIC(dynamic_info, gpu_util_rate, (unsigned)((value + 5) / 10));
    gpu_info->base.gpu_util_rate_measured = true;
  }

  // Hz, rounded to MHz. The maximum is the limit of the devfreq policy, which a
  // power mode can set below what the hardware does.
  if (tegra_read_ull(gpu_info->devfreq_path, "cur_freq", &value))
    SET_GPUINFO_DYNAMIC(dynamic_info, gpu_clock_speed, (unsigned)((value + 500000) / 1000000));
  if (tegra_read_ull(gpu_info->devfreq_path, "max_freq", &value))
    SET_GPUINFO_DYNAMIC(dynamic_info, gpu_clock_speed_max, (unsigned)((value + 500000) / 1000000));

  // Millidegrees Celsius, rounded down. A temperature below zero does not parse
  // and is left out.
  if (tegra_read_ull(gpu_info->thermal_path, "temp", &value))
    SET_GPUINFO_DYNAMIC(dynamic_info, gpu_temp, (unsigned)(value / 1000));

  // The fan of the module, which cools the whole SoC: the PWM duty the kernel
  // asks for (0 to 255) as a percentage, and the speed the tachometer measures.
  if (tegra_read_ull(gpu_info->fan_pwm_path, "pwm1", &value) && value <= TEGRA_PWM_MAX)
    SET_GPUINFO_DYNAMIC(dynamic_info, fan_speed, (unsigned)((value * 100 + TEGRA_PWM_MAX / 2) / TEGRA_PWM_MAX));
  if (tegra_read_ull(gpu_info->fan_rpm_path, "rpm", &value) && value <= UINT_MAX)
    SET_GPUINFO_DYNAMIC(dynamic_info, fan_rpm, (unsigned)value);

  // Memory. Only the RAM of the system is filled here (MemTotal and
  // MemAvailable of /proc/meminfo), as system memory. The memory of the GPU
  // itself (total_memory, used_memory) is left unset: nothing reports it for
  // the device. When the processes can be listed, the common code derives it
  // from them: used is the nvmap memory of the processes, total is that plus
  // the available RAM. Otherwise the interface shows the RAM of the system.
  gpuinfo_refresh_system_memory(dynamic_info);
}

// One line of the nvmap clients file, which the kernel prints as
//   "%-18s %18s %8u %10lluK": client name, process name, PID, size in KiB.
// It is read from its end, as the names can hold spaces. The header and the
// total line have no PID and are refused.
static bool tegra_parse_nvmap_client(char *line, pid_t *pid, unsigned long long *bytes) {
  size_t length = strlen(line);
  while (length && isspace((unsigned char)line[length - 1]))
    line[--length] = '\0';
  if (length < 2 || line[length - 1] != 'K')
    return false;
  line[--length] = '\0';

  char *size_field = strrchr(line, ' ');
  if (!size_field || !isdigit((unsigned char)size_field[1]))
    return false;
  char *endptr;
  unsigned long long kibibytes = strtoull(size_field + 1, &endptr, 10);
  if (*endptr || kibibytes > ULLONG_MAX / 1024)
    return false;

  while (size_field > line && size_field[-1] == ' ')
    size_field--;
  *size_field = '\0';
  char *pid_field = strrchr(line, ' ');
  if (!pid_field || !isdigit((unsigned char)pid_field[1]))
    return false;
  unsigned long long pid_value = strtoull(pid_field + 1, &endptr, 10);
  if (*endptr || pid_value > INT_MAX)
    return false;

  *pid = (pid_t)pid_value;
  *bytes = kibibytes * 1024;
  return true;
}

// Fills the process list from the nvmap clients file. A process can hold
// several clients: their sizes are added. The kernel divides a buffer shared
// between clients by the number of its holders, so the sizes can be summed.
// False when the content is not the expected one or memory is missing.
static bool tegra_read_nvmap_clients(FILE *fp, struct gpu_info *gpu_info) {
  char *line = NULL;
  size_t line_size = 0;
  bool ok = getline(&line, &line_size, fp) != -1 && !strncmp(line, "CLIENT", strlen("CLIENT"));

  while (ok && getline(&line, &line_size, fp) != -1) {
    pid_t pid;
    unsigned long long bytes;
    // PID 0 is the kernel, and a client without memory has nothing to show.
    if (!tegra_parse_nvmap_client(line, &pid, &bytes) || pid == 0 || bytes == 0)
      continue;

    struct gpu_process *process = NULL;
    for (unsigned i = 0; i < gpu_info->processes_count && !process; ++i) {
      if (gpu_info->processes[i].pid == pid)
        process = &gpu_info->processes[i];
    }
    if (process) {
      if (bytes > ULLONG_MAX - process->gpu_memory_usage)
        ok = false;
      else
        process->gpu_memory_usage += bytes;
      continue;
    }

    if (gpu_info->processes_count == gpu_info->processes_array_size) {
      unsigned new_size = gpu_info->processes_array_size + COMMON_PROCESS_LINEAR_REALLOC_INC;
      struct gpu_process *processes = reallocarray(gpu_info->processes, new_size, sizeof(*gpu_info->processes));
      if (!processes) {
        ok = false;
        continue;
      }
      gpu_info->processes = processes;
      gpu_info->processes_array_size = new_size;
    }
    process = &gpu_info->processes[gpu_info->processes_count++];
    memset(process, 0, sizeof(*process));
    // nvmap serves every user of the GPU and of the video and camera engines,
    // and does not tell them apart.
    process->type = gpu_process_unknown;
    process->pid = pid;
    SET_GPUINFO_PROCESS(process, gpu_memory_usage, bytes);
  }
  ok = ok && !ferror(fp);
  free(line);
  return ok;
}

void gpuinfo_tegra_get_running_processes(struct gpu_info *_gpu_info) {
  // The only per-process information of Tegra is the nvmap memory, in debugfs,
  // which only root can read. Without it the list stays empty, and an empty
  // list then does not mean that no process uses the GPU.
  _gpu_info->processes_count = 0;
  _gpu_info->processes_query_succeeded = false;

  FILE *fp = fopen(TEGRA_NVMAP_CLIENTS, "r");
  if (!fp)
    return;
  if (tegra_read_nvmap_clients(fp, _gpu_info))
    _gpu_info->processes_query_succeeded = true;
  else
    _gpu_info->processes_count = 0;
  fclose(fp);
}
