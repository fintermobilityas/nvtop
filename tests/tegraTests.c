/* SPDX-License-Identifier: GPL-3.0-or-later */

/* Include the backend to exercise it on fixture files and on a copy of the sysfs files of a Jetson AGX Xavier, without
 * a Tegra. */
#include "../src/extract_gpuinfo_tegra.c"

#include <errno.h>
#include <ftw.h>
#include <sys/stat.h>

#define CHECK(condition)                                                                                               \
  do {                                                                                                                 \
    if (!(condition)) {                                                                                                \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                                                  \
      return false;                                                                                                    \
    }                                                                                                                  \
  } while (0)

#define KiB(x) ((unsigned long long)(x) << 10)

static FILE *open_fixture(const char *name) {
  char path[PATH_MAX];
  snprintf(path, sizeof(path), "%s/%s", TEGRA_FIXTURE_DIR, name);
  FILE *file = fopen(path, "r");
  if (!file)
    perror(path);
  return file;
}

static const struct gpu_process *find_process(const struct gpu_info *info, pid_t pid) {
  for (unsigned i = 0; i < info->processes_count; ++i)
    if (info->processes[i].pid == pid)
      return &info->processes[i];
  return NULL;
}

/* The clients file as nvmap prints it, with the lines of the kernel, of a client
 * without memory and of the total, which are not processes to list. */
static bool check_clients_fixture(const struct gpu_info *info) {
  const struct {
    pid_t pid;
    unsigned long long bytes;
  } expected[] = {
      {1642, KiB(3756)},
      {1318, KiB(61440) + KiB(4096)}, /* Two clients of one process */
      {2345, KiB(1024)},              /* A process name with a space */
      {4194304, KiB(4194304)},        /* The largest PID, and a size over 4 GiB */
  };
  CHECK(info->processes_count == sizeof(expected) / sizeof(*expected));
  for (unsigned i = 0; i < sizeof(expected) / sizeof(*expected); ++i) {
    const struct gpu_process *process = find_process(info, expected[i].pid);
    CHECK(process);
    CHECK(GPUINFO_PROCESS_FIELD_VALID(process, gpu_memory_usage));
    CHECK(process->gpu_memory_usage == expected[i].bytes);
    CHECK(process->type == gpu_process_unknown);
    /* Tegra has no utilization per process. */
    CHECK(!GPUINFO_PROCESS_FIELD_VALID(process, gpu_usage));
  }
  CHECK(!find_process(info, 0) && !find_process(info, 1019));
  return true;
}

static bool nvmap_clients(void) {
  struct gpu_info info = {0};
  /* A second read reuses the process array. */
  for (unsigned round = 0; round < 2; ++round) {
    FILE *file = open_fixture("clients");
    CHECK(file);
    info.processes_count = 0;
    bool ok = tegra_read_nvmap_clients(file, &info);
    fclose(file);
    CHECK(ok);
    CHECK(check_clients_fixture(&info));
  }
  free(info.processes);
  return true;
}

/* A file that does not start with the header of the clients file is refused, even if its lines would parse. */
static bool nvmap_other_format(void) {
  struct gpu_info info = {0};
  FILE *file = open_fixture("other_format");
  CHECK(file);
  bool ok = tegra_read_nvmap_clients(file, &info);
  fclose(file);
  CHECK(!ok);
  free(info.processes);
  return true;
}

static bool nvmap_client_line(void) {
  const struct {
    const char *line;
    bool ok;
    pid_t pid;
    unsigned long long bytes;
  } cases[] = {
      {"user                   gst-launch-1.0     1642       3756K\n", true, 1642, KiB(3756)},
      {"user                   nvargus-daemon     1019          0K\n", true, 1019, 0},
      {"user                      Web Content     2345       1024K\n", true, 2345, KiB(1024)},
      {"display                        kernel        0       8192K\n", true, 0, KiB(8192)},
      {"user x 1 2K", true, 1, KiB(2)},
      {"CLIENT                        PROCESS      PID        SIZE\n", false, 0, 0},
      {"total                                                    4272812K\n", false, 0, 0},
      {"user                             Xorg     1318      61440\n", false, 0, 0},
      {"user                             Xorg     1318      61440M\n", false, 0, 0},
      {"user                             Xorg     -1318     61440K\n", false, 0, 0},
      {"user                             Xorg     1318     -61440K\n", false, 0, 0},
      {"user                             Xorg     0x52      61440K\n", false, 0, 0},
      {"user                             Xorg 99999999999        1K\n", false, 0, 0},
      {"user                             Xorg     1318 18014398509481984K\n", false, 0, 0},
      {"61440K\n", false, 0, 0},
      {"K\n", false, 0, 0},
      {"\n", false, 0, 0},
      {"", false, 0, 0},
  };
  for (unsigned i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
    char line[128];
    pid_t pid = -1;
    unsigned long long bytes = 0;
    snprintf(line, sizeof(line), "%s", cases[i].line);
    CHECK(tegra_parse_nvmap_client(line, &pid, &bytes) == cases[i].ok);
    if (cases[i].ok)
      CHECK(pid == cases[i].pid && bytes == cases[i].bytes);
  }
  return true;
}

/* The load files only cover a short time, so that a refresh reports the mean of several reads. */
static bool load_mean(void) {
  struct tegra_load_mean mean = {0};
  unsigned per_mille = 0;
  /* A file that could not be read has no mean. */
  CHECK(!tegra_load_per_mille(&mean, &per_mille));

  /* A decoder working on one camera stream: idle at most reads, busy at a few. */
  const unsigned decoder_reads[TEGRA_LOAD_READS] = {0, 0, 0, 230, 0, 0, 0, 0, 0, 4, 0, 0, 0, 0, 0, 0};
  for (unsigned i = 0; i < TEGRA_LOAD_READS; ++i)
    tegra_load_add(&mean, decoder_reads[i]);
  CHECK(tegra_load_per_mille(&mean, &per_mille) && per_mille == 15); /* 234 / 16 = 14.6 */

  /* Two decoders: the rate is the average of their means, and the busiest one is the one with the higher mean, not
   * the one with the highest read. */
  struct tegra_load_mean decoders[2] = {mean, {0}};
  const unsigned other_reads[TEGRA_LOAD_READS] = {40, 60, 40, 60, 40, 60, 40, 60, 40, 60, 40, 60, 40, 60, 40, 60};
  for (unsigned i = 0; i < TEGRA_LOAD_READS; ++i)
    tegra_load_add(&decoders[1], other_reads[i]);
  unsigned average = 0, busiest = 0;
  CHECK(tegra_video_engines_rate(decoders, 2, &average, &busiest));
  CHECK(average == 3); /* (15 + 50) / 2 = 32.5 per mille */
  CHECK(busiest == 5);

  /* An instance that could not be read is left out of the average. */
  struct tegra_load_mean one_read[2] = {{0}, decoders[1]};
  CHECK(tegra_video_engines_rate(one_read, 2, &average, &busiest));
  CHECK(average == 5 && busiest == 5);
  struct tegra_load_mean none_read[2] = {{0}, {0}};
  CHECK(!tegra_video_engines_rate(none_read, 2, &average, &busiest));
  CHECK(!tegra_video_engines_rate(decoders, 0, &average, &busiest));
  return true;
}

static int remove_entry(const char *path, const struct stat *st, int flag, struct FTW *ftw) {
  (void)st;
  (void)flag;
  (void)ftw;
  return remove(path);
}

/* Writes a file below the root, creating the directories on its way. */
static bool write_file(const char *root, const char *name, const char *content) {
  char path[PATH_MAX];
  snprintf(path, sizeof(path), "%s/%s", root, name);
  for (char *slash = path + strlen(root) + 1; (slash = strchr(slash, '/')); ++slash) {
    *slash = '\0';
    if (mkdir(path, 0755) && errno != EEXIST)
      return false;
    *slash = '/';
  }
  FILE *file = fopen(path, "w");
  if (!file)
    return false;
  fputs(content, file);
  return fclose(file) == 0;
}

static bool remove_file(const char *root, const char *name) {
  char path[PATH_MAX];
  snprintf(path, sizeof(path), "%s/%s", root, name);
  return remove(path) == 0;
}

static bool copy_fixture(const char *fixture, const char *root, const char *name) {
  char content[4096];
  FILE *file = open_fixture(fixture);
  if (!file)
    return false;
  size_t length = fread(content, 1, sizeof(content) - 1, file);
  fclose(file);
  content[length] = '\0';
  return write_file(root, name, content);
}

/* The files the backend reads on a Jetson AGX Xavier with L4T R35.7, as root sees them, with the values of a busy
 * system. The driver directory links to the device, as the kernel lays it out. */
static bool make_xavier(char *root) {
  static char gk20a_driver_dir[PATH_MAX], platform_devices_dir[PATH_MAX], thermal_class_dir[PATH_MAX],
      hwmon_class_dir[PATH_MAX], nvmap_clients_file[PATH_MAX];
  char path[PATH_MAX];
  CHECK(mkdtemp(root) != NULL);

  CHECK(write_file(root, "devices/17000000.gv11b/load", "257\n"));
  CHECK(write_file(root, "devices/17000000.gv11b/uevent",
                   "DRIVER=gk20a\nOF_NAME=gv11b\nOF_FULLNAME=/gv11b\nOF_COMPATIBLE_0=nvidia,gv11b\n"
                   "OF_COMPATIBLE_N=1\nMODALIAS=of:Ngv11bT(null)Cnvidia,gv11b\n"));
  CHECK(write_file(root, "devices/17000000.gv11b/devfreq/17000000.gv11b/cur_freq", "114750000\n"));
  CHECK(write_file(root, "devices/17000000.gv11b/devfreq/17000000.gv11b/max_freq", "1377000000\n"));
  CHECK(write_file(root, "drivers/gk20a/uevent", ""));
  CHECK(write_file(root, "drivers/gk20a/bind", ""));
  snprintf(path, sizeof(path), "%s/drivers/gk20a/17000000.gv11b", root);
  CHECK(symlink("../../devices/17000000.gv11b", path) == 0);

  const struct {
    const char *name, *compatible, *load;
  } engines[] = {
      {"15480000.nvdec", "nvidia,tegra194-nvdec", "0\n"},   {"15140000.nvdec1", "nvidia,tegra194-nvdec", "1000\n"},
      {"154c0000.nvenc", "nvidia,tegra194-nvenc", "304\n"}, {"15a80000.nvenc1", "nvidia,tegra194-nvenc", "95\n"},
      {"15340000.vic", "nvidia,tegra194-vic", "500\n"},     {"15380000.nvjpg", "nvidia,tegra194-nvjpg", NULL},
  };
  for (unsigned i = 0; i < sizeof(engines) / sizeof(*engines); ++i) {
    char name[PATH_MAX], uevent[256];
    snprintf(name, sizeof(name), "platform/%s/uevent", engines[i].name);
    snprintf(uevent, sizeof(uevent), "DRIVER=falcon\nOF_COMPATIBLE_0=%s\nOF_COMPATIBLE_N=1\n", engines[i].compatible);
    CHECK(write_file(root, name, uevent));
    snprintf(name, sizeof(name), "platform/%s/load", engines[i].name);
    if (engines[i].load)
      CHECK(write_file(root, name, engines[i].load));
  }
  /* A platform device with a load file and no device tree node. */
  CHECK(write_file(root, "platform/serial8250/load", "1\n"));
  CHECK(write_file(root, "platform/serial8250/uevent", "DRIVER=serial8250\n"));

  CHECK(write_file(root, "thermal/thermal_zone0/type", "CPU-therm\n"));
  CHECK(write_file(root, "thermal/thermal_zone0/temp", "61000\n"));
  CHECK(write_file(root, "thermal/thermal_zone1/type", "GPU-therm\n"));
  CHECK(write_file(root, "thermal/thermal_zone1/temp", "57500\n"));
  CHECK(write_file(root, "thermal/thermal_zone1/trip_point_0_type", "critical\n"));
  CHECK(write_file(root, "thermal/thermal_zone1/trip_point_0_temp", "98000\n"));
  CHECK(write_file(root, "thermal/thermal_zone1/trip_point_1_type", "passive\n"));
  CHECK(write_file(root, "thermal/thermal_zone1/trip_point_1_temp", "92500\n"));
  CHECK(write_file(root, "thermal/thermal_zone1/trip_point_2_type", "active\n"));
  CHECK(write_file(root, "thermal/thermal_zone1/trip_point_2_temp", "70000\n"));
  CHECK(write_file(root, "thermal/cooling_device0/type", "GPU-therm\n"));

  CHECK(write_file(root, "hwmon/hwmon2/name", "pwm_tach\n"));
  CHECK(write_file(root, "hwmon/hwmon2/rpm", "2164\n"));
  CHECK(write_file(root, "hwmon/hwmon3/name", "ina3221\n"));
  CHECK(write_file(root, "hwmon/hwmon3/in1_label", "CPU\n"));
  CHECK(write_file(root, "hwmon/hwmon3/in1_input", "19160\n"));
  CHECK(write_file(root, "hwmon/hwmon3/curr1_input", "208\n"));
  CHECK(write_file(root, "hwmon/hwmon3/in2_label", "GPU\n"));
  CHECK(write_file(root, "hwmon/hwmon3/in2_input", "19168\n"));
  CHECK(write_file(root, "hwmon/hwmon3/curr2_input", "1250\n"));
  CHECK(write_file(root, "hwmon/hwmon3/in3_label", "SOC\n"));
  CHECK(write_file(root, "hwmon/hwmon3/in3_input", "19176\n"));
  CHECK(write_file(root, "hwmon/hwmon3/curr3_input", "136\n"));
  CHECK(write_file(root, "hwmon/hwmon3/in7_label", "sum of shunt voltages\n"));
  CHECK(write_file(root, "hwmon/hwmon4/name", "pwmfan\n"));
  CHECK(write_file(root, "hwmon/hwmon4/pwm1", "120\n"));

  CHECK(copy_fixture("clients", root, "nvmap/clients"));

  snprintf(gk20a_driver_dir, sizeof(gk20a_driver_dir), "%s/drivers/gk20a", root);
  snprintf(platform_devices_dir, sizeof(platform_devices_dir), "%s/platform", root);
  snprintf(thermal_class_dir, sizeof(thermal_class_dir), "%s/thermal", root);
  snprintf(hwmon_class_dir, sizeof(hwmon_class_dir), "%s/hwmon", root);
  snprintf(nvmap_clients_file, sizeof(nvmap_clients_file), "%s/nvmap/clients", root);
  tegra_gk20a_driver_dir = gk20a_driver_dir;
  tegra_platform_devices_dir = platform_devices_dir;
  tegra_thermal_class_dir = thermal_class_dir;
  tegra_hwmon_class_dir = hwmon_class_dir;
  tegra_nvmap_clients_file = nvmap_clients_file;
  /* The files of the copy do not change between two reads: there is nothing to wait for. */
  tegra_load_read_interval_ns = 0;
  return true;
}

static bool remove_xavier(const char *root) {
  gpuinfo_tegra_shutdown();
  CHECK(gpu_infos == NULL && tegra_gpu_count == 0);
  CHECK(nftw(root, remove_entry, 16, FTW_DEPTH | FTW_PHYS) == 0);
  return true;
}

/* Finds the one GPU of the system and fills what does not change. */
static struct gpu_info *discover_xavier(void) {
  static struct list_head devices;
  INIT_LIST_HEAD(&devices);
  unsigned count = 0;
  if (!gpuinfo_tegra_init() || !gpuinfo_tegra_get_device_handles(&devices, &count) || count != 1)
    return NULL;
  struct gpu_info *info = &gpu_infos[0].base;
  gpuinfo_tegra_populate_static_info(info);
  return info;
}

/* Everything the backend reports, as root on the Xavier. */
static bool device_root(void) {
  char root[] = "/tmp/nvtop-tegra-XXXXXX";
  CHECK(make_xavier(root));
  struct gpu_info *info = discover_xavier();
  CHECK(info);
  CHECK(info->vendor == &gpu_vendor_tegra);
  CHECK(info->pdev[0] == '\0');

  const struct gpuinfo_static_info *static_info = &info->static_info;
  CHECK(GPUINFO_STATIC_FIELD_VALID(static_info, device_name));
  CHECK(!strcmp(static_info->device_name, "NVIDIA Tegra Xavier (gv11b)"));
  CHECK(static_info->integrated_graphics && static_info->memory_shared_with_host);
  CHECK(!static_info->encode_decode_shared);
  CHECK(GPUINFO_STATIC_FIELD_VALID(static_info, temperature_shutdown_threshold));
  CHECK(static_info->temperature_shutdown_threshold == 98);
  CHECK(GPUINFO_STATIC_FIELD_VALID(static_info, temperature_slowdown_threshold));
  CHECK(static_info->temperature_slowdown_threshold == 92);

  const struct gpuinfo_dynamic_info *dynamic_info = &info->dynamic_info;
  gpuinfo_tegra_refresh_dynamic_info(info);
  /* 257 per mille */
  CHECK(GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, gpu_util_rate) && dynamic_info->gpu_util_rate == 26);
  CHECK(info->gpu_util_rate_measured);
  /* 114.75 MHz */
  CHECK(GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, gpu_clock_speed) && dynamic_info->gpu_clock_speed == 115);
  CHECK(GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, gpu_clock_speed_max) && dynamic_info->gpu_clock_speed_max == 1377);
  /* The GPU zone, not the CPU one or the cooling device of the same name */
  CHECK(GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, gpu_temp) && dynamic_info->gpu_temp == 57);
  /* A PWM duty of 120 out of 255 */
  CHECK(GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, fan_speed) && dynamic_info->fan_speed == 47);
  CHECK(GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, fan_rpm) && dynamic_info->fan_rpm == 2164);
  /* The rail labelled GPU, here the second one: 19168 mV x 1250 mA */
  CHECK(GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, power_draw) && dynamic_info->power_draw == 23960);
  CHECK(!GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, power_draw_max));
  /* Encoders at 304 and 95 per mille, decoders at 0 and 1000; the compositor is not counted */
  CHECK(GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, encoder_rate) && dynamic_info->encoder_rate == 20);
  CHECK(GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, encoder_busiest_engine_rate));
  CHECK(dynamic_info->encoder_busiest_engine_rate == 30);
  CHECK(GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, decoder_rate) && dynamic_info->decoder_rate == 50);
  CHECK(GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, decoder_busiest_engine_rate));
  CHECK(dynamic_info->decoder_busiest_engine_rate == 100);
  /* The memory of the GPU is not known before the processes are */
  CHECK(!GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, total_memory));
  CHECK(!GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, used_memory));
  CHECK(GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, system_total_memory));
  CHECK(GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, system_free_memory));

  gpuinfo_tegra_get_running_processes(info);
  CHECK(info->processes_query_succeeded);
  CHECK(check_clients_fixture(info));
  /* The common code derives the memory of the GPU from its processes. */
  unsigned long long used = KiB(3756) + KiB(61440) + KiB(4096) + KiB(1024) + KiB(4194304);
  struct gpuinfo_dynamic_info *writable_info = &info->dynamic_info;
  SET_GPUINFO_DYNAMIC(writable_info, system_total_memory, KiB(31734472));
  SET_GPUINFO_DYNAMIC(writable_info, system_free_memory, KiB(17437212));
  gpuinfo_fix_shared_memory_from_process_info(info);
  CHECK(GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, used_memory) && dynamic_info->used_memory == used);
  CHECK(dynamic_info->free_memory == KiB(17437212) && dynamic_info->total_memory == used + KiB(17437212));
  CHECK(!gpuinfo_get_memory_display(info, false).system_memory);

  /* Enumerating twice is refused instead of leaking the device array. */
  LIST_HEAD(again);
  unsigned count = 1;
  CHECK(!gpuinfo_tegra_get_device_handles(&again, &count));
  CHECK(count == 0);

  free(info->processes);
  info->processes = NULL;
  return remove_xavier(root);
}

/* A user who is not root reads neither the power monitor nor debugfs: no power, and no claim about the processes. */
static bool device_user(void) {
  char root[] = "/tmp/nvtop-tegra-XXXXXX";
  CHECK(make_xavier(root));
  /* The tests may run as root, who reads files of any mode: the files are removed instead. */
  CHECK(remove_file(root, "hwmon/hwmon3/in1_label") && remove_file(root, "hwmon/hwmon3/in2_label"));
  CHECK(remove_file(root, "hwmon/hwmon3/in3_label") && remove_file(root, "hwmon/hwmon3/in7_label"));
  CHECK(remove_file(root, "nvmap/clients"));

  struct gpu_info *info = discover_xavier();
  CHECK(info);
  struct gpuinfo_dynamic_info *dynamic_info = &info->dynamic_info;
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, gpu_util_rate) && dynamic_info->gpu_util_rate == 26);
  CHECK(GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, encoder_rate) && dynamic_info->encoder_rate == 20);
  CHECK(GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, decoder_rate) && dynamic_info->decoder_rate == 50);
  CHECK(!GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, power_draw));

  gpuinfo_tegra_get_running_processes(info);
  CHECK(!info->processes_query_succeeded);
  CHECK(info->processes_count == 0);
  /* Nothing is known of the memory of the GPU: the RAM of the system is shown. */
  SET_GPUINFO_DYNAMIC(dynamic_info, system_total_memory, KiB(31734472));
  SET_GPUINFO_DYNAMIC(dynamic_info, system_free_memory, KiB(17437212));
  gpuinfo_fix_shared_memory_from_process_info(info);
  CHECK(!GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, used_memory));
  CHECK(!GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, total_memory));
  struct gpuinfo_memory_display display = gpuinfo_get_memory_display(info, false);
  CHECK(display.system_memory);
  CHECK(display.total_memory == KiB(31734472) && display.used_memory == KiB(31734472) - KiB(17437212));
  return remove_xavier(root);
}

/* Values that cannot be right, or files that went away, leave their field unset rather than showing a guess. */
static bool device_unreadable(void) {
  char root[] = "/tmp/nvtop-tegra-XXXXXX";
  CHECK(make_xavier(root));
  struct gpu_info *info = discover_xavier();
  CHECK(info);
  const struct gpuinfo_dynamic_info *dynamic_info = &info->dynamic_info;

  /* More than the 1000 per mille of the GPU; a video engine is capped instead. */
  CHECK(write_file(root, "devices/17000000.gv11b/load", "1001\n"));
  CHECK(write_file(root, "platform/154c0000.nvenc/load", "1200\n"));
  CHECK(write_file(root, "platform/15a80000.nvenc1/load", "1000\n"));
  CHECK(write_file(root, "hwmon/hwmon4/pwm1", "256\n"));
  CHECK(write_file(root, "thermal/thermal_zone1/temp", "-1500\n"));
  /* One decoder is gone: the other one is all there is to report. */
  CHECK(remove_file(root, "platform/15140000.nvdec1/load"));
  /* A disabled rail has no current. */
  CHECK(remove_file(root, "hwmon/hwmon3/curr2_input"));
  CHECK(copy_fixture("other_format", root, "nvmap/clients"));

  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(!GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, gpu_util_rate));
  CHECK(!info->gpu_util_rate_measured);
  CHECK(GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, encoder_rate) && dynamic_info->encoder_rate == 100);
  CHECK(dynamic_info->encoder_busiest_engine_rate == 100);
  CHECK(GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, decoder_rate) && dynamic_info->decoder_rate == 0);
  CHECK(!GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, fan_speed));
  CHECK(GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, fan_rpm));
  CHECK(!GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, gpu_temp));
  CHECK(!GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, power_draw));
  CHECK(GPUINFO_DYNAMIC_FIELD_VALID(dynamic_info, gpu_clock_speed));

  gpuinfo_tegra_get_running_processes(info);
  CHECK(!info->processes_query_succeeded && info->processes_count == 0);
  free(info->processes);
  info->processes = NULL;
  return remove_xavier(root);
}

/* Another chip of nvgpu is shown by its chip name; a system without the driver has no device. */
static bool device_other(void) {
  char root[] = "/tmp/nvtop-tegra-XXXXXX";
  CHECK(make_xavier(root));
  CHECK(write_file(root, "devices/17000000.gv11b/uevent", "DRIVER=gk20a\nOF_COMPATIBLE_0=nvidia,ga10b\n"));
  struct gpu_info *info = discover_xavier();
  CHECK(info);
  CHECK(!strcmp(info->static_info.device_name, "NVIDIA Tegra (ga10b)"));
  gpuinfo_tegra_shutdown();

  CHECK(write_file(root, "devices/17000000.gv11b/uevent", "DRIVER=gk20a\n"));
  info = discover_xavier();
  CHECK(info);
  CHECK(!strcmp(info->static_info.device_name, "NVIDIA Tegra"));
  gpuinfo_tegra_shutdown();

  /* The driver is there without a device: nothing is listed. */
  CHECK(remove_file(root, "drivers/gk20a/17000000.gv11b"));
  LIST_HEAD(devices);
  unsigned count = 1;
  CHECK(gpuinfo_tegra_init());
  CHECK(gpuinfo_tegra_get_device_handles(&devices, &count));
  CHECK(count == 0 && list_empty(&devices));

  CHECK(remove_file(root, "drivers/gk20a/uevent") && remove_file(root, "drivers/gk20a/bind"));
  CHECK(remove_file(root, "drivers/gk20a"));
  CHECK(!gpuinfo_tegra_init());
  return remove_xavier(root);
}

int main(int argc, char **argv) {
  const struct {
    const char *name;
    bool (*run)(void);
  } tests[] = {
      {"nvmap_clients", nvmap_clients},
      {"nvmap_other_format", nvmap_other_format},
      {"nvmap_client_line", nvmap_client_line},
      {"load_mean", load_mean},
      {"device_root", device_root},
      {"device_user", device_user},
      {"device_unreadable", device_unreadable},
      {"device_other", device_other},
  };
  for (unsigned i = 0; argc == 2 && i < sizeof(tests) / sizeof(*tests); ++i)
    if (!strcmp(argv[1], tests[i].name))
      return tests[i].run() ? EXIT_SUCCESS : EXIT_FAILURE;
  fprintf(stderr, "Unknown test case\n");
  return EXIT_FAILURE;
}
