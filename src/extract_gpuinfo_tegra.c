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
// Written against a Jetson AGX Xavier (Tegra194, GPU gv11b) on L4T R35.7,
// kernel 5.10. The files used, relative to the GPU platform device found
// through /sys/bus/platform/drivers/gk20a:
//   counters                  busy and total cycles of the GPU, see
//                             tegra_gpu_utilization()
//   load                      busy time of the GPU over a short time, 0 to 1000
//                             (per mille), used when the counters cannot be
//   devfreq/<dev>/cur_freq    GPU clock in Hz
//   devfreq/<dev>/max_freq    highest GPU clock the devfreq policy allows, in Hz
// and from the rest of the system:
//   the thermal zone of type GPU-therm       temperature and trip points, m°C
//   the hwmon devices pwmfan and pwm_tach    PWM duty and speed of the fan
//   the hwmon device ina3221, rail GPU       voltage in mV, current in mA (root)
//   load of the NVENC and NVDEC devices      busy time over a short time, 0 to
//                                            1000 (per mille), see
//                                            tegra_sampler_main()
//   the clock emc of the clock debugfs       clock of the memory, in Hz (root)
//   /sys/kernel/nvpmodel_emc_cap/emc         highest clock of the memory the
//                                            power mode allows, in Hz
//   /proc/meminfo                            the RAM, which the GPU shares
//   /sys/kernel/debug/nvmap/iovmm/clients    nvmap memory per process (root)
//
// What is not reported, because Tegra does not expose it:
//   - the GPU utilization of each process;
//   - the memory of the GPU for a user who cannot read debugfs: nvmap only
//     accounts it there;
//   - the load of the video image compositor (VIC), which is neither an encoder
//     nor a decoder, and of the JPEG engine, which has no load file.
//
// The sensors, the video engines and the nvmap memory belong to the SoC, not
// to one GPU device, so a single GPU is reported: the first one bound to the
// driver, in the order of their names. No Tegra this was written for has more.

#include "nvtop/common.h"
#include "nvtop/extract_gpuinfo_common.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define TEGRA_GPU_THERMAL_ZONE "GPU-therm"
#define TEGRA_FAN_PWM_HWMON "pwmfan"
#define TEGRA_FAN_TACH_HWMON "pwm_tach"
#define TEGRA_POWER_HWMON "ina3221"
#define TEGRA_POWER_RAIL "GPU"
#define TEGRA_POWER_CHANNELS 3 // An INA3221 measures three rails
#define TEGRA_ENCODER_COMPATIBLE "-nvenc"
#define TEGRA_DECODER_COMPATIBLE "-nvdec"
#define TEGRA_MAX_VIDEO_ENGINES 4
#define TEGRA_PATH_MAX 512
#define TEGRA_LOAD_MAX 1000
#define TEGRA_PWM_MAX 255
// The cycle counters of the GPU are 31 bits wide (pwr_pmu_idle_count_value)
#define TEGRA_COUNTER_MASK 0x7fffffffULL
// Longest time between two reads of the counters for their difference to be
// used. Nothing in the driver gives the clock of the total counter; on Xavier
// it counted 207 million cycles a second, which wraps it every 10 seconds.
#define TEGRA_COUNTERS_MAX_INTERVAL_NS UINT64_C(5000000000)
// Inode of the initial PID namespace (PROC_PID_INIT_INO of the kernel)
#define TEGRA_INITIAL_PID_NAMESPACE_INODE 0xEFFFFFFCU

// Where the files are read. Only the tests point these elsewhere.
static const char *tegra_gk20a_driver_dir = "/sys/bus/platform/drivers/gk20a";
static const char *tegra_platform_devices_dir = "/sys/bus/platform/devices";
static const char *tegra_thermal_class_dir = "/sys/class/thermal";
static const char *tegra_hwmon_class_dir = "/sys/class/hwmon";
static const char *tegra_nvmap_clients_file = "/sys/kernel/debug/nvmap/iovmm/clients";
static const char *tegra_emc_clk_dir = "/sys/kernel/debug/clk/emc";
static const char *tegra_emc_bpmp_clk_dir = "/sys/kernel/debug/bpmp/debug/clk/emc";
static const char *tegra_emc_cap_dir = "/sys/kernel/nvpmodel_emc_cap";
// Time between two reads of the load files of the video engines, in
// nanoseconds. Zero keeps the sampler thread from being started.
static long tegra_sampler_interval_ns = 20000000;

// Mean of the reads of one load file, in per mille.
struct tegra_load_mean {
  unsigned long long sum;
  unsigned count;
};

// The instances of one kind of video engine. Xavier has two encoders (nvenc,
// nvenc1) and two decoders (nvdec, nvdec1).
struct tegra_video_engines {
  char path[TEGRA_MAX_VIDEO_ENGINES][TEGRA_PATH_MAX];   // /sys/bus/platform/devices/<address>.<engine>
  struct tegra_load_mean load[TEGRA_MAX_VIDEO_ENGINES]; // Reads since the last refresh, under tegra_sampler_lock
  int load_fd[TEGRA_MAX_VIDEO_ENGINES];                 // The load files kept open, under tegra_sampler_read_lock
  unsigned count;
};

struct gpu_info_tegra {
  struct gpu_info base;
  char device_path[TEGRA_PATH_MAX];  // /sys/bus/platform/drivers/gk20a/<address>.<chip>
  char thermal_path[TEGRA_PATH_MAX]; // /sys/class/thermal/thermal_zoneN, empty when absent
  char fan_pwm_path[TEGRA_PATH_MAX]; // /sys/class/hwmon/hwmonN of the PWM fan, empty when absent
  char fan_rpm_path[TEGRA_PATH_MAX]; // /sys/class/hwmon/hwmonN of the fan tachometer, empty when absent
  char power_path[TEGRA_PATH_MAX];   // /sys/class/hwmon/hwmonN of the power monitor, empty when absent
  unsigned power_channel;            // Channel of the GPU rail on the power monitor, from 1
  struct tegra_video_engines encoders, decoders;
  char chip[32]; // GPU chip name of nvgpu, e.g. gv11b
  // The previous read of the cycle counters of the GPU
  bool counters_valid;
  unsigned long long busy_cycles, total_cycles;
  uint64_t counters_time_ns;
  double total_cycles_per_ns; // Rate of the total counter at the last difference used, 0 when unknown
};

static bool gpuinfo_tegra_init(void);
static void gpuinfo_tegra_shutdown(void);
static const char *gpuinfo_tegra_last_error_string(void);
static bool gpuinfo_tegra_get_device_handles(struct list_head *devices, unsigned *count);
static void gpuinfo_tegra_populate_static_info(struct gpu_info *_gpu_info);
static void gpuinfo_tegra_refresh_dynamic_info(struct gpu_info *_gpu_info);
static void gpuinfo_tegra_get_running_processes(struct gpu_info *_gpu_info);
static void gpuinfo_tegra_set_monitored(struct gpu_info *_gpu_info, bool monitored);

struct gpu_vendor gpu_vendor_tegra = {
    .init = gpuinfo_tegra_init,
    .shutdown = gpuinfo_tegra_shutdown,
    .last_error_string = gpuinfo_tegra_last_error_string,
    .get_device_handles = gpuinfo_tegra_get_device_handles,
    .populate_static_info = gpuinfo_tegra_populate_static_info,
    .refresh_dynamic_info = gpuinfo_tegra_refresh_dynamic_info,
    .refresh_running_processes = gpuinfo_tegra_get_running_processes,
    .set_monitored = gpuinfo_tegra_set_monitored,
    .name = "Tegra",
};

// The one GPU reported, NULL before the enumeration and after the shutdown
static struct gpu_info_tegra *tegra_gpu;

// The thread reading the load of the video engines between two refreshes
static pthread_mutex_t tegra_sampler_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t tegra_sampler_read_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t tegra_sampler_thread;
static bool tegra_sampler_started;
static bool tegra_sampler_failed;
static bool tegra_sampler_stop; // Under tegra_sampler_lock

__attribute__((constructor)) static void init_extract_gpuinfo_tegra(void) { register_gpu_vendor(&gpu_vendor_tegra); }

// Marketing names of the chips this backend was checked on. Other nvgpu chips
// are shown by their chip name only.
static const struct {
  const char *chip;
  const char *name;
} tegra_chip_names[] = {
    {"gv11b", "NVIDIA Tegra Xavier (gv11b)"},
};

static uint64_t tegra_monotonic_ns(void) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

// The PIDs of the nvmap client list are those of the initial PID namespace. In
// another one, as in a container given the debugfs of its host, such a PID
// names another process or none. The namespace of this process is the initial
// one when its inode is the one the kernel reserves for it; without a /proc
// showing this process it cannot be told.
static bool tegra_pid_namespace_is_initial(void) {
  struct stat namespace_stat;
  return stat("/proc/self/ns/pid", &namespace_stat) == 0 && namespace_stat.st_ino == TEGRA_INITIAL_PID_NAMESPACE_INODE;
}

// The tests replace the clock and the namespace check.
static uint64_t (*tegra_clock_ns)(void) = tegra_monotonic_ns;
static bool (*tegra_in_initial_pid_namespace)(void) = tegra_pid_namespace_is_initial;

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

// First line of a file, without its end of line. False when the line does not
// fit: a part of a value is not a value.
static bool tegra_read_line(const char *directory, const char *file, char *line, size_t size) {
  char path[TEGRA_PATH_MAX];
  if (!directory[0] || !tegra_path(path, sizeof(path), "%s/%s", directory, file))
    return false;
  FILE *fp = fopen(path, "r");
  if (!fp)
    return false;
  bool ok = fgets(line, size, fp) != NULL;
  if (ok) {
    size_t length = strcspn(line, "\n");
    // Without an end of line, the line is complete only at the end of the file.
    ok = line[length] == '\n' || fgetc(fp) == EOF;
    line[length] = '\0';
  }
  fclose(fp);
  return ok;
}

// An unsigned number from its first digit to the end of the string. A negative
// number, which a temperature can be, is refused rather than read as a large
// one.
static bool tegra_parse_ull(const char *string, unsigned long long *value) {
  char *endptr;
  if (!isdigit((unsigned char)string[0]))
    return false;
  errno = 0;
  *value = strtoull(string, &endptr, 10);
  return !errno && *endptr == '\0';
}

// An unsigned number alone on the first line of a file.
static bool tegra_read_ull(const char *directory, const char *file, unsigned long long *value) {
  char line[32];
  return tegra_read_line(directory, file, line, sizeof(line)) && tegra_parse_ull(line, value);
}

// Whether a file holds the expected line, e.g. the name of a hwmon device.
static bool tegra_file_is(const char *directory, const char *file, const char *expected) {
  char content[64];
  return tegra_read_line(directory, file, content, sizeof(content)) && !strcmp(content, expected);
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
    char path[TEGRA_PATH_MAX];
    if (!tegra_path(path, sizeof(path), "%s/%s", class_dir, entry->d_name) || !tegra_file_is(path, attribute, expected))
      continue;
    tegra_path(found, found_size, "%s", path);
    break;
  }
  closedir(dir);
  return found[0] != '\0';
}

// The devices bound to the driver are the links of its directory to a device
// of a bus. Its other entries (bind, uevent, the link to the module) are not.
static bool tegra_is_gpu_device(const char *name, char *device_path, size_t size) {
  char subsystem_path[TEGRA_PATH_MAX];
  struct stat link_stat;
  return name[0] != '.' && tegra_path(device_path, size, "%s/%s", tegra_gk20a_driver_dir, name) &&
         lstat(device_path, &link_stat) == 0 && S_ISLNK(link_stat.st_mode) &&
         tegra_path(subsystem_path, sizeof(subsystem_path), "%s/subsystem", device_path) &&
         access(subsystem_path, F_OK) == 0;
}

// First device tree compatible of a platform device, from its uevent file,
// e.g. OF_COMPATIBLE_0=nvidia,gv11b.
static bool tegra_read_compatible(const char *device_path, char *compatible, size_t size) {
  static const char compatible_key[] = "OF_COMPATIBLE_0=";
  char path[TEGRA_PATH_MAX], line[128];
  if (!tegra_path(path, sizeof(path), "%s/uevent", device_path))
    return false;
  FILE *fp = fopen(path, "r");
  if (!fp)
    return false;
  bool found = false;
  while (!found && fgets(line, sizeof(line), fp)) {
    if (strncmp(line, compatible_key, sizeof(compatible_key) - 1))
      continue;
    line[strcspn(line, "\n")] = '\0';
    snprintf(compatible, size, "%.*s", (int)size - 1, line + sizeof(compatible_key) - 1);
    found = true;
  }
  fclose(fp);
  return found;
}

// The chip name is the compatible of the GPU without its vendor.
static void tegra_read_chip(struct gpu_info_tegra *gpu_info) {
  char compatible[sizeof(gpu_info->chip)];
  gpu_info->chip[0] = '\0';
  if (!tegra_read_compatible(gpu_info->device_path, compatible, sizeof(compatible)))
    return;
  const char *comma = strchr(compatible, ',');
  snprintf(gpu_info->chip, sizeof(gpu_info->chip), "%s", comma ? comma + 1 : compatible);
}

// nvgpu registers one devfreq device, named like the GPU device, under it.
static bool tegra_find_devfreq(const struct gpu_info_tegra *gpu_info, char *devfreq_path, size_t size) {
  char devfreq_dir[TEGRA_PATH_MAX];
  devfreq_path[0] = '\0';
  if (!tegra_path(devfreq_dir, sizeof(devfreq_dir), "%s/devfreq", gpu_info->device_path))
    return false;
  DIR *dir = opendir(devfreq_dir);
  if (!dir)
    return false;
  struct dirent *entry;
  while (!devfreq_path[0] && (entry = readdir(dir))) {
    if (entry->d_name[0] != '.')
      tegra_path(devfreq_path, size, "%s/%s", devfreq_dir, entry->d_name);
  }
  closedir(dir);
  return devfreq_path[0] != '\0';
}

// Whether the channel of a hwmon device is the rail of the GPU on an INA3221.
static bool tegra_is_power_rail(const char *hwmon_path, unsigned channel) {
  char file[32];
  snprintf(file, sizeof(file), "in%u_label", channel);
  return channel && tegra_file_is(hwmon_path, "name", TEGRA_POWER_HWMON) &&
         tegra_file_is(hwmon_path, file, TEGRA_POWER_RAIL);
}

// The rail of the GPU on the INA3221 power monitor, found by its label, which
// comes from the device tree. The driver of Linux for Tegra only lets root
// read the monitor: for another user no rail is found and no power is shown.
static void tegra_find_power_rail(struct gpu_info_tegra *gpu_info) {
  gpu_info->power_path[0] = '\0';
  gpu_info->power_channel = 0;
  DIR *dir = opendir(tegra_hwmon_class_dir);
  if (!dir)
    return;
  struct dirent *entry;
  while (!gpu_info->power_channel && (entry = readdir(dir))) {
    char path[TEGRA_PATH_MAX];
    if (strncmp(entry->d_name, "hwmon", strlen("hwmon")) ||
        !tegra_path(path, sizeof(path), "%s/%s", tegra_hwmon_class_dir, entry->d_name))
      continue;
    for (unsigned channel = 1; channel <= TEGRA_POWER_CHANNELS && !gpu_info->power_channel; ++channel) {
      if (tegra_is_power_rail(path, channel) &&
          tegra_path(gpu_info->power_path, sizeof(gpu_info->power_path), "%s", path))
        gpu_info->power_channel = channel;
    }
  }
  closedir(dir);
}

// The thermal zones and the hwmon devices are numbered in the order they
// appear, which a driver bound again changes. A path found earlier is only
// used while it still names what it was found for, and is searched again
// otherwise.
static void tegra_check_sensors(struct gpu_info_tegra *gpu_info) {
  if (!tegra_file_is(gpu_info->thermal_path, "type", TEGRA_GPU_THERMAL_ZONE))
    tegra_find_class_entry(tegra_thermal_class_dir, "thermal_zone", "type", TEGRA_GPU_THERMAL_ZONE,
                           gpu_info->thermal_path, sizeof(gpu_info->thermal_path));
  if (!tegra_file_is(gpu_info->fan_pwm_path, "name", TEGRA_FAN_PWM_HWMON))
    tegra_find_class_entry(tegra_hwmon_class_dir, "hwmon", "name", TEGRA_FAN_PWM_HWMON, gpu_info->fan_pwm_path,
                           sizeof(gpu_info->fan_pwm_path));
  if (!tegra_file_is(gpu_info->fan_rpm_path, "name", TEGRA_FAN_TACH_HWMON))
    tegra_find_class_entry(tegra_hwmon_class_dir, "hwmon", "name", TEGRA_FAN_TACH_HWMON, gpu_info->fan_rpm_path,
                           sizeof(gpu_info->fan_rpm_path));
  if (!tegra_is_power_rail(gpu_info->power_path, gpu_info->power_channel))
    tegra_find_power_rail(gpu_info);
}

static bool tegra_has_suffix(const char *string, const char *suffix) {
  size_t length = strlen(string), suffix_length = strlen(suffix);
  return length >= suffix_length && !strcmp(string + length - suffix_length, suffix);
}

// The video engines are platform devices of their own, beside the GPU. The
// ones with a load file are told apart by their compatible, e.g.
// nvidia,tegra194-nvenc for both 154c0000.nvenc and 15a80000.nvenc1. Platform
// devices are named after their address, so that these paths do not change.
static void tegra_find_video_engines(struct gpu_info_tegra *gpu_info) {
  gpu_info->encoders.count = 0;
  gpu_info->decoders.count = 0;
  for (unsigned i = 0; i < TEGRA_MAX_VIDEO_ENGINES; ++i)
    gpu_info->encoders.load_fd[i] = gpu_info->decoders.load_fd[i] = -1;
  DIR *dir = opendir(tegra_platform_devices_dir);
  if (!dir)
    return;
  struct dirent *entry;
  while ((entry = readdir(dir))) {
    char path[TEGRA_PATH_MAX], load_path[TEGRA_PATH_MAX], compatible[64];
    if (entry->d_name[0] == '.' ||
        !tegra_path(path, sizeof(path), "%s/%s", tegra_platform_devices_dir, entry->d_name) ||
        !tegra_path(load_path, sizeof(load_path), "%s/load", path) || access(load_path, F_OK) ||
        !tegra_read_compatible(path, compatible, sizeof(compatible)))
      continue;
    struct tegra_video_engines *engines = NULL;
    if (tegra_has_suffix(compatible, TEGRA_ENCODER_COMPATIBLE))
      engines = &gpu_info->encoders;
    else if (tegra_has_suffix(compatible, TEGRA_DECODER_COMPATIBLE))
      engines = &gpu_info->decoders;
    if (engines && engines->count < TEGRA_MAX_VIDEO_ENGINES &&
        tegra_path(engines->path[engines->count], TEGRA_PATH_MAX, "%s", path))
      engines->count++;
  }
  closedir(dir);
}

// One read of the load file of each instance of a video engine. The files are
// read fifty times a second: they are kept open and read again from their
// start, which costs a fraction of opening them each time. A file that fails
// is opened again at the next read. The arithmetic of the activity monitor
// does not exclude a value above 1000 per mille, which counts as fully busy.
static void tegra_read_engines_load(struct tegra_video_engines *engines, unsigned long long *load, bool *read) {
  for (unsigned i = 0; i < engines->count; ++i) {
    char path[TEGRA_PATH_MAX], line[32];
    read[i] = false;
    if (engines->load_fd[i] < 0 && tegra_path(path, sizeof(path), "%s/load", engines->path[i]))
      engines->load_fd[i] = open(path, O_RDONLY | O_CLOEXEC);
    if (engines->load_fd[i] < 0)
      continue;
    ssize_t length = pread(engines->load_fd[i], line, sizeof(line) - 1, 0);
    if (length <= 0) {
      close(engines->load_fd[i]);
      engines->load_fd[i] = -1;
      continue;
    }
    line[length] = '\0';
    // A line that does not fit is not a number.
    if (length == sizeof(line) - 1 && !strchr(line, '\n'))
      continue;
    line[strcspn(line, "\n")] = '\0';
    read[i] = tegra_parse_ull(line, &load[i]);
    if (read[i] && load[i] > TEGRA_LOAD_MAX)
      load[i] = TEGRA_LOAD_MAX;
  }
}

static void tegra_close_engines_load(struct tegra_video_engines *engines) {
  for (unsigned i = 0; i < TEGRA_MAX_VIDEO_ENGINES; ++i) {
    if (engines->load_fd[i] >= 0)
      close(engines->load_fd[i]);
    engines->load_fd[i] = -1;
  }
}

static void tegra_add_engines_load(struct tegra_video_engines *engines, const unsigned long long *load,
                                   const bool *read) {
  for (unsigned i = 0; i < engines->count; ++i) {
    if (read[i]) {
      engines->load[i].sum += load[i];
      engines->load[i].count++;
    }
  }
}

// Reads the load of every video engine once and adds it to the reads since
// the last refresh. The files are read without the lock of these reads, which
// a refresh must not wait for.
static void tegra_sample_video_engines(struct gpu_info_tegra *gpu_info) {
  unsigned long long encoders_load[TEGRA_MAX_VIDEO_ENGINES], decoders_load[TEGRA_MAX_VIDEO_ENGINES];
  bool encoders_read[TEGRA_MAX_VIDEO_ENGINES], decoders_read[TEGRA_MAX_VIDEO_ENGINES];
  pthread_mutex_lock(&tegra_sampler_read_lock);
  tegra_read_engines_load(&gpu_info->encoders, encoders_load, encoders_read);
  tegra_read_engines_load(&gpu_info->decoders, decoders_load, decoders_read);
  pthread_mutex_unlock(&tegra_sampler_read_lock);
  pthread_mutex_lock(&tegra_sampler_lock);
  tegra_add_engines_load(&gpu_info->encoders, encoders_load, encoders_read);
  tegra_add_engines_load(&gpu_info->decoders, decoders_load, decoders_read);
  pthread_mutex_unlock(&tegra_sampler_lock);
}

// The load file of a video engine does not cover the time between two
// refreshes. The engine has a hardware activity monitor, which the driver sets
// to a sample period of 80 microseconds and an averaging coefficient of 4
// (host1x_actmon_t194.c), and the file is one read of the averaged count of
// that monitor: with the usual meaning of the coefficient, a running average
// over 2^4 periods, about a millisecond. One read per refresh therefore shows
// an engine that decodes a camera stream as idle most of the time, and now and
// then as busy. Nothing counts the busy time of these engines, so this thread
// reads the files every 20 ms and a refresh reports the mean of the reads
// since the previous one, without waiting. While the monitor of an engine is
// off, the driver answers 0 without waking anything up.
static void *tegra_sampler_main(void *arg) {
  struct gpu_info_tegra *gpu_info = arg;
  const struct timespec interval = {.tv_sec = 0, .tv_nsec = tegra_sampler_interval_ns};
  for (;;) {
    pthread_mutex_lock(&tegra_sampler_lock);
    bool stop = tegra_sampler_stop;
    pthread_mutex_unlock(&tegra_sampler_lock);
    if (stop)
      break;
    tegra_sample_video_engines(gpu_info);
    nanosleep(&interval, NULL);
  }
  return NULL;
}

// Starts the sampler thread, with every signal blocked: the handlers of nvtop
// are for its main thread, which a signal has to interrupt.
static void tegra_sampler_start(struct gpu_info_tegra *gpu_info) {
  if (tegra_sampler_started || tegra_sampler_failed || tegra_sampler_interval_ns <= 0 ||
      !(gpu_info->encoders.count + gpu_info->decoders.count))
    return;
  sigset_t all_signals, previous_signals;
  sigfillset(&all_signals);
  tegra_sampler_stop = false;
  bool masked = pthread_sigmask(SIG_BLOCK, &all_signals, &previous_signals) == 0;
  if (!masked || pthread_create(&tegra_sampler_thread, NULL, tegra_sampler_main, gpu_info) != 0)
    tegra_sampler_failed = true; // A refresh then reports the one read it does itself
  else
    tegra_sampler_started = true;
  if (masked)
    pthread_sigmask(SIG_SETMASK, &previous_signals, NULL);
}

static void tegra_sampler_join(void) {
  if (!tegra_sampler_started)
    return;
  pthread_mutex_lock(&tegra_sampler_lock);
  tegra_sampler_stop = true;
  pthread_mutex_unlock(&tegra_sampler_lock);
  pthread_join(tegra_sampler_thread, NULL);
  tegra_sampler_started = false;
}

// Takes the reads of the engines since the last refresh. False when an
// instance was not read meanwhile.
static bool tegra_take_engines_load(struct tegra_video_engines *engines, struct tegra_load_mean *load) {
  bool complete = true;
  for (unsigned i = 0; i < engines->count; ++i) {
    load[i] = engines->load[i];
    complete = complete && load[i].count;
  }
  return complete;
}

// Utilization of one kind of video engine since the last refresh, in percent.
// As a stream runs on one instance, the rate is the average of the instances,
// and busiest is the instance with the highest mean, not the highest read. Both
// are rounded once, from the exact means. An instance that could not be read
// may be the busy one: the rates are then unknown, and false is returned.
static bool tegra_video_engines_rate(const struct tegra_load_mean *load, unsigned count, unsigned *average,
                                     unsigned *busiest) {
  double sum = 0., highest = 0.;
  if (!count)
    return false;
  for (unsigned i = 0; i < count; ++i) {
    if (!load[i].count)
      return false;
    double per_mille = (double)load[i].sum / load[i].count;
    if (per_mille > highest)
      highest = per_mille;
    sum += per_mille;
  }
  *average = (unsigned)(sum / count / 10. + .5);
  *busiest = (unsigned)(highest / 10. + .5);
  return true;
}

// The two numbers of the counters file of the GPU: the cycles it was busy and
// the cycles gone by, in this order (counters_show() of nvgpu prints the idle
// counters 1 and 2 of the PMU, which gk20a_pmu_init_perfmon_counter() sets up
// for it).
static bool tegra_read_counters(const struct gpu_info_tegra *gpu_info, unsigned long long *busy,
                                unsigned long long *total) {
  char line[64];
  if (!tegra_read_line(gpu_info->device_path, "counters", line, sizeof(line)))
    return false;
  char *space = strchr(line, ' ');
  if (!space)
    return false;
  *space = '\0';
  return tegra_parse_ull(line, busy) && tegra_parse_ull(space + 1, total) && *busy <= TEGRA_COUNTER_MASK &&
         *total <= TEGRA_COUNTER_MASK;
}

// Utilization of the GPU, in percent.
//
// The load file is a sample of a short time: each read asks the PMU firmware,
// which the driver sets to a sample period of 16.7 ms (pmu_perfmon.c), and a
// GPU running inference read anything from 0 to 900 per mille from one read to
// the next. The counters file has what the time between two refreshes needs:
// the cycles the GPU was busy and the cycles gone by, counted by the PMU. The
// utilization is the ratio of their differences since the previous refresh.
//
// The counters are 31 bits wide and start again from zero when full, the total
// one about every 10 seconds, and when the GPU is powered on again; the file
// reads "0 0" while it is powered off; and anybody reading the counters_reset
// file zeroes them. A difference is therefore used only when:
//   - both reads succeeded less than TEGRA_COUNTERS_MAX_INTERVAL_NS apart, and
//     the GPU was not powered off at either;
//   - the GPU was not busy for more cycles than went by;
//   - if the total counter is lower than before, its difference modulo 2^31 is
//     within a quarter of what the time since the previous read makes at the
//     rate of the last difference used, which a counter that started again
//     from zero rarely is.
// Otherwise, as at the first refresh, the load file is read once. Its 0 while
// the GPU is powered off is the right answer.
static bool tegra_gpu_utilization(struct gpu_info_tegra *gpu_info, unsigned *rate) {
  unsigned long long busy, total, load;
  uint64_t now = tegra_clock_ns();
  bool was_valid = gpu_info->counters_valid;
  bool have_rate = false;

  gpu_info->counters_valid = tegra_read_counters(gpu_info, &busy, &total) && (busy || total);
  if (gpu_info->counters_valid && was_valid && now > gpu_info->counters_time_ns &&
      now - gpu_info->counters_time_ns <= TEGRA_COUNTERS_MAX_INTERVAL_NS) {
    uint64_t elapsed = now - gpu_info->counters_time_ns;
    unsigned long long busy_delta = (busy - gpu_info->busy_cycles) & TEGRA_COUNTER_MASK;
    unsigned long long total_delta = (total - gpu_info->total_cycles) & TEGRA_COUNTER_MASK;
    bool usable = total_delta && busy_delta <= total_delta;
    if (usable && total < gpu_info->total_cycles) {
      double expected = gpu_info->total_cycles_per_ns * (double)elapsed;
      double difference = (double)total_delta - expected;
      usable = expected > 0. && difference <= expected / 4. && -difference <= expected / 4.;
    }
    if (usable) {
      *rate = (unsigned)((busy_delta * 100 + total_delta / 2) / total_delta);
      gpu_info->total_cycles_per_ns = (double)total_delta / (double)elapsed;
      have_rate = true;
    }
  }
  if (gpu_info->counters_valid) {
    gpu_info->busy_cycles = busy;
    gpu_info->total_cycles = total;
    gpu_info->counters_time_ns = now;
  }
  if (have_rate)
    return true;

  // A value above the 1000 per mille of the GPU is not a load.
  if (!tegra_read_ull(gpu_info->device_path, "load", &load) || load > TEGRA_LOAD_MAX)
    return false;
  *rate = (unsigned)((load + 5) / 10);
  return true;
}

bool gpuinfo_tegra_init(void) { return access(tegra_gk20a_driver_dir, F_OK) == 0; }

void gpuinfo_tegra_shutdown(void) {
  tegra_sampler_join();
  tegra_sampler_failed = false;
  if (tegra_gpu) {
    tegra_close_engines_load(&tegra_gpu->encoders);
    tegra_close_engines_load(&tegra_gpu->decoders);
  }
  free(tegra_gpu);
  tegra_gpu = NULL;
}

const char *gpuinfo_tegra_last_error_string(void) { return "Err"; }

bool gpuinfo_tegra_get_device_handles(struct list_head *devices, unsigned *count) {
  *count = 0;
  // Enumerating twice would leak the device of the first time.
  if (tegra_gpu)
    return false;
  DIR *dir = opendir(tegra_gk20a_driver_dir);
  if (!dir)
    return false;

  // The first device in the order of the names, whatever the order of the directory
  struct dirent *entry;
  char device_path[TEGRA_PATH_MAX], first_device_path[TEGRA_PATH_MAX] = "";
  while ((entry = readdir(dir))) {
    if (tegra_is_gpu_device(entry->d_name, device_path, sizeof(device_path)) &&
        (!first_device_path[0] || strcmp(device_path, first_device_path) < 0))
      snprintf(first_device_path, sizeof(first_device_path), "%s", device_path);
  }
  closedir(dir);
  if (!first_device_path[0])
    return true;

  struct gpu_info_tegra *gpu_info = calloc(1, sizeof(*gpu_info));
  if (!gpu_info)
    return false;
  gpu_info->base.vendor = &gpu_vendor_tegra;
  snprintf(gpu_info->device_path, sizeof(gpu_info->device_path), "%s", first_device_path);
  tegra_read_chip(gpu_info);
  // The SoC has one GPU temperature sensor and the module one fan.
  tegra_check_sensors(gpu_info);
  tegra_find_video_engines(gpu_info);
  list_add_tail(&gpu_info->base.list, devices);
  tegra_gpu = gpu_info;

  *count = 1;
  return true;
}

// Number of a trip point from the name of its type file, trip_point_<n>_type.
static bool tegra_trip_point_index(const char *name, unsigned *trip) {
  int length = 0;
  return sscanf(name, "trip_point_%u_type%n", trip, &length) == 1 && length > 0 && name[length] == '\0';
}

void gpuinfo_tegra_populate_static_info(struct gpu_info *_gpu_info) {
  struct gpu_info_tegra *gpu_info = container_of(_gpu_info, struct gpu_info_tegra, base);
  struct gpuinfo_static_info *static_info = &gpu_info->base.static_info;

  static_info->integrated_graphics = true;
  // The encoders and the decoders are engines of their own.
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
  // a passive one is where the kernel starts throttling, a critical one where
  // it shuts the system down. The lowest of each type is the one reached
  // first; a trip point that cannot be read is left out.
  DIR *dir = gpu_info->thermal_path[0] ? opendir(gpu_info->thermal_path) : NULL;
  struct dirent *entry;
  while (dir && (entry = readdir(dir))) {
    char file[64], type[32];
    unsigned trip;
    unsigned long long millidegrees;
    if (!tegra_trip_point_index(entry->d_name, &trip) ||
        !tegra_read_line(gpu_info->thermal_path, entry->d_name, type, sizeof(type)))
      continue;
    snprintf(file, sizeof(file), "trip_point_%u_temp", trip);
    if (!tegra_read_ull(gpu_info->thermal_path, file, &millidegrees) || millidegrees / 1000 > UINT_MAX)
      continue;
    unsigned degrees = (unsigned)(millidegrees / 1000);
    if (!strcmp(type, "critical") && (!GPUINFO_STATIC_FIELD_VALID(static_info, temperature_shutdown_threshold) ||
                                      degrees < static_info->temperature_shutdown_threshold))
      SET_GPUINFO_STATIC(static_info, temperature_shutdown_threshold, degrees);
    else if (!strcmp(type, "passive") && (!GPUINFO_STATIC_FIELD_VALID(static_info, temperature_slowdown_threshold) ||
                                          degrees < static_info->temperature_slowdown_threshold))
      SET_GPUINFO_STATIC(static_info, temperature_slowdown_threshold, degrees);
  }
  if (dir)
    closedir(dir);
}

// A clock in Hz rounded to MHz, false when it does not fit.
static bool tegra_hz_to_mhz(unsigned long long hz, unsigned *mhz) {
  unsigned long long rounded = hz / 1000000 + (hz % 1000000 >= 500000);
  if (rounded > UINT_MAX)
    return false;
  *mhz = (unsigned)rounded;
  return true;
}

// A clock in Hz, alone in a file, rounded to MHz. False for a clock that is not
// set, like the "no limit" of the clock framework, which does not fit.
static bool tegra_read_mhz(const char *directory, const char *file, unsigned *mhz) {
  unsigned long long hz;
  return tegra_read_ull(directory, file, &hz) && hz && tegra_hz_to_mhz(hz, mhz);
}

void gpuinfo_tegra_refresh_dynamic_info(struct gpu_info *_gpu_info) {
  struct gpu_info_tegra *gpu_info = container_of(_gpu_info, struct gpu_info_tegra, base);
  struct gpuinfo_dynamic_info *dynamic_info = &gpu_info->base.dynamic_info;
  unsigned long long value;
  unsigned rate;

  RESET_ALL(dynamic_info->valid);
  tegra_check_sensors(gpu_info);

  // The utilization of the whole GPU is the only one there is, so the
  // processes have nothing to add to it.
  gpu_info->base.gpu_util_rate_measured = false;
  if (tegra_gpu_utilization(gpu_info, &rate)) {
    SET_GPUINFO_DYNAMIC(dynamic_info, gpu_util_rate, rate);
    gpu_info->base.gpu_util_rate_measured = true;
  }

  // Hz, rounded to MHz. The maximum is the limit of the devfreq policy, which a
  // power mode can set below what the hardware does. Each is read by itself.
  char devfreq_path[TEGRA_PATH_MAX];
  if (tegra_find_devfreq(gpu_info, devfreq_path, sizeof(devfreq_path))) {
    if (tegra_read_ull(devfreq_path, "cur_freq", &value) && tegra_hz_to_mhz(value, &rate))
      SET_GPUINFO_DYNAMIC(dynamic_info, gpu_clock_speed, rate);
    if (tegra_read_ull(devfreq_path, "max_freq", &value) && tegra_hz_to_mhz(value, &rate))
      SET_GPUINFO_DYNAMIC(dynamic_info, gpu_clock_speed_max, rate);
  }

  // The GPU has no memory of its own: its memory clock is the one of the RAM,
  // the clock emc of the external memory controller. Its rate is only in
  // debugfs, in the directory of the clock framework of Linux or, failing
  // that, in the one of the BPMP firmware, which has the same clock. The
  // maximum is the limit set on the clock, if any, else the highest rate the
  // power mode allows, which every user can read, else what the firmware
  // gives as the highest rate.
  if (tegra_read_mhz(tegra_emc_clk_dir, "clk_rate", &rate) || tegra_read_mhz(tegra_emc_bpmp_clk_dir, "rate", &rate))
    SET_GPUINFO_DYNAMIC(dynamic_info, mem_clock_speed, rate);
  if (tegra_read_mhz(tegra_emc_clk_dir, "clk_max_rate", &rate) || tegra_read_mhz(tegra_emc_cap_dir, "emc", &rate) ||
      tegra_read_mhz(tegra_emc_bpmp_clk_dir, "max_rate", &rate))
    SET_GPUINFO_DYNAMIC(dynamic_info, mem_clock_speed_max, rate);

  // Millidegrees Celsius, rounded down. A temperature below zero is left out.
  if (tegra_read_ull(gpu_info->thermal_path, "temp", &value) && value / 1000 <= UINT_MAX)
    SET_GPUINFO_DYNAMIC(dynamic_info, gpu_temp, (unsigned)(value / 1000));

  // The fan of the module, which cools the whole SoC: the PWM duty the kernel
  // asks for (0 to 255) as a percentage, and the speed the tachometer measures.
  if (tegra_read_ull(gpu_info->fan_pwm_path, "pwm1", &value) && value <= TEGRA_PWM_MAX)
    SET_GPUINFO_DYNAMIC(dynamic_info, fan_speed, (unsigned)((value * 100 + TEGRA_PWM_MAX / 2) / TEGRA_PWM_MAX));
  if (tegra_read_ull(gpu_info->fan_rpm_path, "rpm", &value) && value <= UINT_MAX)
    SET_GPUINFO_DYNAMIC(dynamic_info, fan_rpm, (unsigned)value);

  // Power of the GPU rail: its bus voltage in mV times its current in mA, which
  // gives microwatts, rounded to milliwatts.
  if (gpu_info->power_channel) {
    char file[32];
    unsigned long long millivolts, milliamperes;
    snprintf(file, sizeof(file), "in%u_input", gpu_info->power_channel);
    bool ok = tegra_read_ull(gpu_info->power_path, file, &millivolts);
    snprintf(file, sizeof(file), "curr%u_input", gpu_info->power_channel);
    ok = ok && tegra_read_ull(gpu_info->power_path, file, &milliamperes);
    if (ok && millivolts <= UINT_MAX && milliamperes <= UINT_MAX) {
      unsigned long long microwatts = millivolts * milliamperes;
      unsigned long long milliwatts = microwatts / 1000 + (microwatts % 1000 >= 500);
      if (milliwatts <= UINT_MAX)
        SET_GPUINFO_DYNAMIC(dynamic_info, power_draw, (unsigned)milliwatts);
    }
  }

  // The video engines, from the reads of the sampler thread since the last
  // refresh. The first refresh, a refresh that comes before the thread read
  // anything, and a system where the thread could not be started report the
  // one read done here.
  struct tegra_load_mean encoders_load[TEGRA_MAX_VIDEO_ENGINES], decoders_load[TEGRA_MAX_VIDEO_ENGINES];
  bool complete = false;
  for (unsigned attempt = 0; attempt < 2 && !complete; ++attempt) {
    if (attempt)
      tegra_sample_video_engines(gpu_info);
    pthread_mutex_lock(&tegra_sampler_lock);
    complete = tegra_take_engines_load(&gpu_info->encoders, encoders_load);
    complete = tegra_take_engines_load(&gpu_info->decoders, decoders_load) && complete;
    if (complete || attempt) {
      memset(gpu_info->encoders.load, 0, sizeof(gpu_info->encoders.load));
      memset(gpu_info->decoders.load, 0, sizeof(gpu_info->decoders.load));
    }
    pthread_mutex_unlock(&tegra_sampler_lock);
  }
  tegra_sampler_start(gpu_info);

  unsigned average, busiest;
  if (tegra_video_engines_rate(encoders_load, gpu_info->encoders.count, &average, &busiest)) {
    SET_GPUINFO_DYNAMIC(dynamic_info, encoder_rate, average);
    if (gpu_info->encoders.count > 1)
      SET_GPUINFO_DYNAMIC(dynamic_info, encoder_busiest_engine_rate, busiest);
  }
  if (tegra_video_engines_rate(decoders_load, gpu_info->decoders.count, &average, &busiest)) {
    SET_GPUINFO_DYNAMIC(dynamic_info, decoder_rate, average);
    if (gpu_info->decoders.count > 1)
      SET_GPUINFO_DYNAMIC(dynamic_info, decoder_busiest_engine_rate, busiest);
  }

  // Memory. Only the RAM of the system is filled here (MemTotal and
  // MemAvailable of /proc/meminfo), as system memory. The memory of the GPU
  // itself (total_memory, used_memory) is left unset: nothing reports it for
  // the device. When the processes can be listed, the common code derives it
  // from them: used is the nvmap memory of the processes, total is that plus
  // the available RAM. Otherwise the interface shows the RAM of the system.
  gpuinfo_refresh_system_memory(dynamic_info);
}

// The sampler thread only runs, and the load files are only kept open, while
// the device is monitored. The next refresh starts and opens them again.
void gpuinfo_tegra_set_monitored(struct gpu_info *_gpu_info, bool monitored) {
  struct gpu_info_tegra *gpu_info = container_of(_gpu_info, struct gpu_info_tegra, base);
  if (monitored)
    return;
  tegra_sampler_join();
  tegra_close_engines_load(&gpu_info->encoders);
  tegra_close_engines_load(&gpu_info->decoders);
  // What was read before is not the load of the time that follows.
  memset(gpu_info->encoders.load, 0, sizeof(gpu_info->encoders.load));
  memset(gpu_info->decoders.load, 0, sizeof(gpu_info->decoders.load));
  gpu_info->counters_valid = false;
}

// A size as the nvmap client list prints it, a number of KiB followed by K.
static bool tegra_parse_nvmap_size(const char *field, unsigned long long *bytes) {
  char number[32];
  unsigned long long kibibytes;
  size_t length = strlen(field);
  if (length < 2 || length > sizeof(number) || field[length - 1] != 'K')
    return false;
  memcpy(number, field, length - 1);
  number[length - 1] = '\0';
  if (!tegra_parse_ull(number, &kibibytes) || kibibytes > ULLONG_MAX / 1024)
    return false;
  *bytes = kibibytes * 1024;
  return true;
}

// Removes the white space at the end of a line and returns its last field,
// which is cut off the line. NULL when the line is empty.
static char *tegra_cut_last_field(char *line) {
  size_t length = strlen(line);
  while (length && isspace((unsigned char)line[length - 1]))
    line[--length] = '\0';
  if (!length)
    return NULL;
  char *field = line + length;
  while (field > line && !isspace((unsigned char)field[-1]))
    field--;
  char *end = field;
  while (end > line && isspace((unsigned char)end[-1]))
    end--;
  // The field is kept in place: only what precedes it is ended.
  if (end > line)
    end[0] = '\0';
  return field;
}

// One client of the nvmap client list, which the kernel prints as
//   "%-18s %18s %8u %10lluK": client name, process name, PID, size in KiB.
// It is read from its end, as the names can hold spaces.
static bool tegra_parse_nvmap_client(char *line, pid_t *pid, unsigned long long *bytes) {
  unsigned long long pid_value;
  char *size_field = tegra_cut_last_field(line);
  if (!size_field || size_field == line || !tegra_parse_nvmap_size(size_field, bytes))
    return false;
  char *pid_field = tegra_cut_last_field(line);
  // A client has names before its PID.
  if (!pid_field || pid_field == line || !tegra_parse_ull(pid_field, &pid_value) || pid_value > INT_MAX)
    return false;
  *pid = (pid_t)pid_value;
  return true;
}

// The last line of the nvmap client list, "total" and the size of all clients.
static bool tegra_parse_nvmap_total(char *line, unsigned long long *bytes) {
  char *size_field = tegra_cut_last_field(line);
  if (!size_field || size_field == line || !tegra_parse_nvmap_size(size_field, bytes))
    return false;
  char *name = tegra_cut_last_field(line);
  return name && name == line && !strcmp(name, "total");
}

// The first line of the nvmap client list names its four columns.
static bool tegra_is_nvmap_header(char *line) {
  static const char *const columns[] = {"SIZE", "PID", "PROCESS", "CLIENT"};
  for (unsigned i = 0; i < sizeof(columns) / sizeof(columns[0]); ++i) {
    char *field = tegra_cut_last_field(line);
    if (!field || strcmp(field, columns[i]) || (field == line) != (i == 3))
      return false;
  }
  return true;
}

// Fills the process list from the nvmap client list. A process can hold
// several clients: their sizes are added. The kernel divides a buffer shared
// between clients by the number of its holders, so the sizes can be summed.
// The list is only trusted whole: it has to start with its header, hold
// nothing but clients, and end with its total. Anything else, like a list cut
// short, is no list, and false is returned.
static bool tegra_read_nvmap_clients(FILE *fp, struct gpu_info *gpu_info) {
  char *line = NULL;
  size_t line_size = 0;
  bool ok = getline(&line, &line_size, fp) != -1 && tegra_is_nvmap_header(line);
  bool have_total = false;

  while (ok && getline(&line, &line_size, fp) != -1) {
    pid_t pid;
    unsigned long long bytes;
    // Nothing follows the total.
    if (have_total) {
      ok = false;
      break;
    }
    // The parsers cut the line up: each gets its own copy.
    char *copy = strdup(line);
    if (!copy) {
      ok = false;
      break;
    }
    bool is_client = tegra_parse_nvmap_client(copy, &pid, &bytes);
    free(copy);
    if (!is_client) {
      have_total = tegra_parse_nvmap_total(line, &bytes);
      ok = have_total;
      continue;
    }
    // PID 0 is the kernel, and a client without memory has nothing to show.
    if (pid == 0 || bytes == 0)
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
  ok = ok && have_total && !ferror(fp);
  free(line);
  return ok;
}

void gpuinfo_tegra_get_running_processes(struct gpu_info *_gpu_info) {
  // The only per-process information of Tegra is the nvmap memory, in debugfs,
  // which only root can read. Without it the list stays empty, and an empty
  // list then does not mean that no process uses the GPU.
  _gpu_info->processes_count = 0;
  _gpu_info->processes_query_succeeded = false;

  // Outside the initial PID namespace the PIDs of the list are not those of the
  // processes nvtop sees, and would show and let the user signal other ones.
  if (!tegra_in_initial_pid_namespace())
    return;

  FILE *fp = fopen(tegra_nvmap_clients_file, "r");
  if (!fp)
    return;
  if (tegra_read_nvmap_clients(fp, _gpu_info))
    _gpu_info->processes_query_succeeded = true;
  else
    _gpu_info->processes_count = 0;
  fclose(fp);
}
