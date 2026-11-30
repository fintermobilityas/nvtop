/* SPDX-License-Identifier: GPL-3.0-or-later */

/* Include the backend to exercise it on fixture files and on a copy of the sysfs files of a Jetson AGX Xavier, without
 * a Tegra. */
#include "../src/extract_gpuinfo_tegra.c"

#include <ftw.h>

#define CHECK(condition)                                                                                               \
  do {                                                                                                                 \
    if (!(condition)) {                                                                                                \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                                                  \
      return false;                                                                                                    \
    }                                                                                                                  \
  } while (0)

#define KiB(x) ((unsigned long long)(x) << 10)
#define SECOND UINT64_C(1000000000)

/* The time the backend sees, which a test moves itself. */
static uint64_t test_now;
static uint64_t test_clock(void) { return test_now; }

/* The tests may run in a container, which is not in the initial PID namespace. */
static bool test_initial_pid_namespace = true;
static bool test_pid_namespace(void) { return test_initial_pid_namespace; }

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
  bool ok = true;
  /* A second read reuses the process array. */
  for (unsigned round = 0; ok && round < 2; ++round) {
    FILE *file = open_fixture("clients");
    ok = file != NULL;
    if (!ok)
      break;
    info.processes_count = 0;
    ok = tegra_read_nvmap_clients(file, &info) && check_clients_fixture(&info);
    fclose(file);
  }
  free(info.processes);
  CHECK(ok);
  return true;
}

/* Only a whole list is one: a header, clients and nothing else, and the total. */
static bool nvmap_incomplete(void) {
#define HEADER "CLIENT                        PROCESS      PID        SIZE\n"
#define CLIENT "user                   gst-launch-1.0     1642       3756K\n"
#define KERNEL "display                        kernel        0       8192K\n"
#define TOTAL "total                                               11948K\n"
  const struct {
    const char *content;
    bool ok;
    unsigned processes;
  } cases[] = {
      {HEADER CLIENT KERNEL TOTAL, true, 1},
      /* Nobody uses nvmap */
      {HEADER "total                                                   0K\n", true, 0},
      /* Only clients that are skipped on purpose */
      {HEADER KERNEL "user                   nvargus-daemon     1019          0K\n" TOTAL, true, 0},
      {"", false, 0},
      /* Cut after the header, in a client, and before the total */
      {HEADER, false, 0},
      {HEADER CLIENT "user                             Xorg     13", false, 0},
      {HEADER CLIENT, false, 0},
      /* Not the columns of the list */
      {"CLIENT PROCESS PID\n" CLIENT TOTAL, false, 0},
      {"CLIENTS PROCESS PID SIZE\n" CLIENT TOTAL, false, 0},
      {"HANDLE CLIENT PROCESS PID SIZE\n" CLIENT TOTAL, false, 0},
      {CLIENT TOTAL, false, 0},
      /* A line that is neither a client nor the total */
      {HEADER CLIENT "user                             Xorg     1318      61440M\n" TOTAL, false, 0},
      {HEADER CLIENT "\n" TOTAL, false, 0},
      {HEADER CLIENT "sum                                                 11948K\n", false, 0},
      /* Something after the total */
      {HEADER CLIENT TOTAL CLIENT, false, 0},
      {HEADER CLIENT TOTAL TOTAL, false, 0},
  };
  bool ok = true;
  struct gpu_info info = {0};
  for (unsigned i = 0; ok && i < sizeof(cases) / sizeof(*cases); ++i) {
    char content[512];
    snprintf(content, sizeof(content), "%s", cases[i].content);
    /* fmemopen() refuses an empty buffer: the empty list is an empty file. */
    FILE *file = content[0] ? fmemopen(content, strlen(content), "r") : tmpfile();
    ok = file != NULL;
    if (!ok)
      break;
    info.processes_count = 0;
    bool parsed = tegra_read_nvmap_clients(file, &info);
    fclose(file);
    ok = parsed == cases[i].ok && (!parsed || info.processes_count == cases[i].processes);
    if (!ok)
      fprintf(stderr, "nvmap_incomplete: case %u\n", i);
  }
  free(info.processes);
  CHECK(ok);

  /* A file of another format whose lines would parse as clients. */
  FILE *file = open_fixture("other_format");
  CHECK(file);
  struct gpu_info other = {0};
  ok = tegra_read_nvmap_clients(file, &other);
  fclose(file);
  free(other.processes);
  CHECK(!ok);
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
      {"1318      61440K\n", false, 0, 0},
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

/* A GPU bound to the driver: the device, and the link to it in the directory of the driver, as the kernel lays them
 * out. */
static bool add_gpu(const char *root, const char *name, const char *compatible) {
  char file[PATH_MAX], uevent[256], target[PATH_MAX];
  snprintf(file, sizeof(file), "devices/%s/uevent", name);
  snprintf(uevent, sizeof(uevent), "DRIVER=gk20a\nOF_NAME=gv11b\nOF_COMPATIBLE_0=%s\nOF_COMPATIBLE_N=1\n", compatible);
  CHECK(write_file(root, file, uevent));
  snprintf(file, sizeof(file), "devices/%s/subsystem", name);
  CHECK(write_file(root, file, ""));
  snprintf(file, sizeof(file), "%s/drivers/gk20a/%s", root, name);
  snprintf(target, sizeof(target), "../../devices/%s", name);
  CHECK(symlink(target, file) == 0);
  return true;
}

#define GPU "devices/17000000.gv11b/"
#define DEVFREQ GPU "devfreq/17000000.gv11b/"
#define THERMAL "thermal/thermal_zone1/"
#define POWER "hwmon/hwmon3/"
#define EMC_CLK "debug/clk/emc/"
#define EMC_BPMP "debug/bpmp/debug/clk/emc/"

/* The files the backend reads on a Jetson AGX Xavier with L4T R35.7, as root sees them, with the values of a busy
 * system. */
static bool make_xavier(const char *root) {
  static char gk20a_driver_dir[PATH_MAX], platform_devices_dir[PATH_MAX], thermal_class_dir[PATH_MAX],
      hwmon_class_dir[PATH_MAX], nvmap_clients_file[PATH_MAX], emc_clk_dir[PATH_MAX], emc_bpmp_clk_dir[PATH_MAX],
      emc_cap_dir[PATH_MAX];

  /* The entries of the directory of the driver that are no device */
  CHECK(write_file(root, "drivers/gk20a/uevent", ""));
  CHECK(write_file(root, "drivers/gk20a/bind", ""));
  CHECK(write_file(root, "module/nvgpu/uevent", ""));
  char path[PATH_MAX];
  snprintf(path, sizeof(path), "%s/drivers/gk20a/module", root);
  CHECK(symlink("../../module/nvgpu", path) == 0);
  CHECK(add_gpu(root, "17000000.gv11b", "nvidia,gv11b"));
  CHECK(write_file(root, GPU "load", "257\n"));
  CHECK(write_file(root, GPU "counters", "1023223926 148850519\n"));
  CHECK(write_file(root, DEVFREQ "cur_freq", "114750000\n"));
  CHECK(write_file(root, DEVFREQ "max_freq", "1377000000\n"));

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
  CHECK(write_file(root, THERMAL "type", "GPU-therm\n"));
  CHECK(write_file(root, THERMAL "temp", "57500\n"));
  CHECK(write_file(root, THERMAL "trip_point_0_type", "critical\n"));
  CHECK(write_file(root, THERMAL "trip_point_0_temp", "98000\n"));
  CHECK(write_file(root, THERMAL "trip_point_1_type", "passive\n"));
  CHECK(write_file(root, THERMAL "trip_point_1_temp", "92500\n"));
  CHECK(write_file(root, THERMAL "trip_point_2_type", "active\n"));
  CHECK(write_file(root, THERMAL "trip_point_2_temp", "70000\n"));
  CHECK(write_file(root, "thermal/cooling_device0/type", "GPU-therm\n"));

  CHECK(write_file(root, "hwmon/hwmon2/name", "pwm_tach\n"));
  CHECK(write_file(root, "hwmon/hwmon2/rpm", "2164\n"));
  CHECK(write_file(root, POWER "name", "ina3221\n"));
  CHECK(write_file(root, POWER "in1_label", "CPU\n"));
  CHECK(write_file(root, POWER "in1_input", "19160\n"));
  CHECK(write_file(root, POWER "curr1_input", "208\n"));
  CHECK(write_file(root, POWER "in2_label", "GPU\n"));
  CHECK(write_file(root, POWER "in2_input", "19168\n"));
  CHECK(write_file(root, POWER "curr2_input", "1250\n"));
  CHECK(write_file(root, POWER "in3_label", "SOC\n"));
  CHECK(write_file(root, POWER "in3_input", "19176\n"));
  CHECK(write_file(root, POWER "curr3_input", "136\n"));
  CHECK(write_file(root, POWER "in7_label", "sum of shunt voltages\n"));
  CHECK(write_file(root, "hwmon/hwmon4/name", "pwmfan\n"));
  CHECK(write_file(root, "hwmon/hwmon4/pwm1", "120\n"));

  CHECK(copy_fixture("clients", root, "nvmap/clients"));

  /* The clock of the memory at 1600 MHz. No limit is set on it: the clock framework then prints the largest number. */
  CHECK(write_file(root, EMC_CLK "clk_rate", "1600000000\n"));
  CHECK(write_file(root, EMC_CLK "clk_max_rate", "18446744073709551615\n"));
  CHECK(write_file(root, EMC_BPMP "rate", "1600000000\n"));
  CHECK(write_file(root, EMC_BPMP "max_rate", "2133000000\n"));
  CHECK(write_file(root, "nvpmodel_emc_cap/emc", "2133000000\n"));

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
  snprintf(emc_clk_dir, sizeof(emc_clk_dir), "%s/debug/clk/emc", root);
  snprintf(emc_bpmp_clk_dir, sizeof(emc_bpmp_clk_dir), "%s/debug/bpmp/debug/clk/emc", root);
  snprintf(emc_cap_dir, sizeof(emc_cap_dir), "%s/nvpmodel_emc_cap", root);
  tegra_emc_clk_dir = emc_clk_dir;
  tegra_emc_bpmp_clk_dir = emc_bpmp_clk_dir;
  tegra_emc_cap_dir = emc_cap_dir;
  /* No sampler thread, unless a test asks for it: the tests read the load of the video engines when they mean to. */
  tegra_sampler_interval_ns = 0;
  tegra_clock_ns = test_clock;
  test_now = 1000 * SECOND;
  tegra_in_initial_pid_namespace = test_pid_namespace;
  test_initial_pid_namespace = true;
  return true;
}

/* Runs a test on a copy of the files of the Xavier, which is removed whatever the test finds. */
static bool on_xavier(bool (*test)(const char *root)) {
  char root[] = "/tmp/nvtop-tegra-XXXXXX";
  if (!mkdtemp(root)) {
    perror(root);
    return false;
  }
  bool ok = make_xavier(root) && test(root);
  if (tegra_gpu)
    free(tegra_gpu->base.processes);
  gpuinfo_tegra_shutdown();
  if (tegra_gpu || tegra_sampler_started) {
    fprintf(stderr, "%s: the backend did not shut down\n", root);
    ok = false;
  }
  if (nftw(root, remove_entry, 16, FTW_DEPTH | FTW_PHYS)) {
    perror(root);
    ok = false;
  }
  return ok;
}

/* Finds the GPU of the system and fills what does not change. */
static struct gpu_info *discover(void) {
  static struct list_head devices;
  INIT_LIST_HEAD(&devices);
  unsigned count = 0;
  if (!gpuinfo_tegra_init() || !gpuinfo_tegra_get_device_handles(&devices, &count) || count != 1 || !tegra_gpu)
    return NULL;
  gpuinfo_tegra_populate_static_info(&tegra_gpu->base);
  return &tegra_gpu->base;
}

#define DYNAMIC_IS(info, field, value)                                                                                 \
  (GPUINFO_DYNAMIC_FIELD_VALID(&(info)->dynamic_info, field) && (info)->dynamic_info.field == (value))
#define DYNAMIC_UNSET(info, field) (!GPUINFO_DYNAMIC_FIELD_VALID(&(info)->dynamic_info, field))

/* Everything the backend reports, as root on the Xavier. */
static bool device_root_test(const char *root) {
  (void)root;
  struct gpu_info *info = discover();
  CHECK(info);
  CHECK(info->vendor == &gpu_vendor_tegra);
  /* Not a PCI device: the snapshot prints this as the PCI address. */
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

  gpuinfo_tegra_refresh_dynamic_info(info);
  /* The first refresh has one read of the counters: the load file, 257 per mille */
  CHECK(DYNAMIC_IS(info, gpu_util_rate, 26));
  CHECK(info->gpu_util_rate_measured);
  /* 114.75 MHz */
  CHECK(DYNAMIC_IS(info, gpu_clock_speed, 115));
  CHECK(DYNAMIC_IS(info, gpu_clock_speed_max, 1377));
  /* The clock of the RAM, and the highest one the power mode allows, as no limit is set on the clock */
  CHECK(DYNAMIC_IS(info, mem_clock_speed, 1600) && DYNAMIC_IS(info, mem_clock_speed_max, 2133));
  /* The GPU zone, not the CPU one or the cooling device of the same name */
  CHECK(DYNAMIC_IS(info, gpu_temp, 57));
  /* A PWM duty of 120 out of 255 */
  CHECK(DYNAMIC_IS(info, fan_speed, 47));
  CHECK(DYNAMIC_IS(info, fan_rpm, 2164));
  /* The rail labelled GPU, here the second one: 19168 mV x 1250 mA */
  CHECK(DYNAMIC_IS(info, power_draw, 23960));
  CHECK(DYNAMIC_UNSET(info, power_draw_max));
  /* Encoders at 304 and 95 per mille, decoders at 0 and 1000; the compositor is not counted */
  CHECK(DYNAMIC_IS(info, encoder_rate, 20));
  CHECK(DYNAMIC_IS(info, encoder_busiest_engine_rate, 30));
  CHECK(DYNAMIC_IS(info, decoder_rate, 50));
  CHECK(DYNAMIC_IS(info, decoder_busiest_engine_rate, 100));
  /* The memory of the GPU is not known before the processes are */
  CHECK(DYNAMIC_UNSET(info, total_memory) && DYNAMIC_UNSET(info, used_memory));

  gpuinfo_tegra_get_running_processes(info);
  CHECK(info->processes_query_succeeded);
  CHECK(check_clients_fixture(info));
  /* The common code derives the memory of the GPU from its processes. The RAM is the one of the Xavier, not of the
   * machine running the test. */
  unsigned long long used = KiB(3756) + KiB(61440) + KiB(4096) + KiB(1024) + KiB(4194304);
  struct gpuinfo_dynamic_info *dynamic_info = &info->dynamic_info;
  SET_GPUINFO_DYNAMIC(dynamic_info, system_total_memory, KiB(31734472));
  SET_GPUINFO_DYNAMIC(dynamic_info, system_free_memory, KiB(17437212));
  gpuinfo_fix_shared_memory_from_process_info(info);
  CHECK(DYNAMIC_IS(info, used_memory, used));
  CHECK(DYNAMIC_IS(info, free_memory, KiB(17437212)) && DYNAMIC_IS(info, total_memory, used + KiB(17437212)));
  CHECK(!gpuinfo_get_memory_display(info, false).system_memory);

  /* Enumerating twice is refused instead of leaking the device. */
  LIST_HEAD(again);
  unsigned count = 1;
  CHECK(!gpuinfo_tegra_get_device_handles(&again, &count));
  CHECK(count == 0);
  return true;
}

/* A user who is not root reads neither the power monitor nor debugfs: no power, and no claim about the processes. */
static bool device_user_test(const char *root) {
  /* The tests may run as root, who reads files of any mode: the files are removed instead. */
  CHECK(remove_file(root, POWER "in1_label") && remove_file(root, POWER "in2_label"));
  CHECK(remove_file(root, POWER "in3_label") && remove_file(root, POWER "in7_label"));
  CHECK(remove_file(root, "nvmap/clients"));
  CHECK(remove_file(root, EMC_CLK "clk_rate") && remove_file(root, EMC_CLK "clk_max_rate"));
  CHECK(remove_file(root, EMC_BPMP "rate") && remove_file(root, EMC_BPMP "max_rate"));

  struct gpu_info *info = discover();
  CHECK(info);
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_IS(info, gpu_util_rate, 26));
  /* The clock of the memory is in debugfs; the highest one the power mode allows is not. */
  CHECK(DYNAMIC_UNSET(info, mem_clock_speed) && DYNAMIC_IS(info, mem_clock_speed_max, 2133));
  CHECK(DYNAMIC_IS(info, encoder_rate, 20) && DYNAMIC_IS(info, decoder_rate, 50));
  CHECK(DYNAMIC_UNSET(info, power_draw));

  gpuinfo_tegra_get_running_processes(info);
  CHECK(!info->processes_query_succeeded);
  CHECK(info->processes_count == 0);
  /* Nothing is known of the memory of the GPU: the RAM of the system is shown. */
  struct gpuinfo_dynamic_info *dynamic_info = &info->dynamic_info;
  SET_GPUINFO_DYNAMIC(dynamic_info, system_total_memory, KiB(31734472));
  SET_GPUINFO_DYNAMIC(dynamic_info, system_free_memory, KiB(17437212));
  gpuinfo_fix_shared_memory_from_process_info(info);
  CHECK(DYNAMIC_UNSET(info, used_memory) && DYNAMIC_UNSET(info, total_memory));
  struct gpuinfo_memory_display display = gpuinfo_get_memory_display(info, false);
  CHECK(display.system_memory);
  CHECK(display.total_memory == KiB(31734472) && display.used_memory == KiB(31734472) - KiB(17437212));
  return true;
}

/* Outside the initial PID namespace, the PIDs of the list are those of other processes: none is listed, and the list
 * that cannot be used leaves the RAM of the system to show. */
static bool pid_namespace_test(const char *root) {
  (void)root;
  struct gpu_info *info = discover();
  CHECK(info);
  test_initial_pid_namespace = false;
  gpuinfo_tegra_get_running_processes(info);
  CHECK(!info->processes_query_succeeded && info->processes_count == 0);
  test_initial_pid_namespace = true;
  gpuinfo_tegra_get_running_processes(info);
  CHECK(info->processes_query_succeeded && info->processes_count == 4);
  /* A list cut short is no list either, and leaves nothing of what it held. */
  CHECK(write_file(root, "nvmap/clients",
                   "CLIENT                        PROCESS      PID        SIZE\n"
                   "user                   gst-launch-1.0     1642       3756K\n"));
  gpuinfo_tegra_get_running_processes(info);
  CHECK(!info->processes_query_succeeded && info->processes_count == 0);
  return true;
}

static bool set_counters(const char *root, unsigned long long busy, unsigned long long total) {
  char content[64];
  snprintf(content, sizeof(content), "%llu %llu\n", busy, total);
  return write_file(root, GPU "counters", content);
}

/* The utilization of the GPU between two refreshes, from its cycle counters, and the load file when they cannot tell.
 * The load file says 90%, which no difference of the counters below makes. */
static bool gpu_counters_test(const char *root) {
  struct gpu_info *info = discover();
  CHECK(info);
  CHECK(write_file(root, GPU "load", "900\n"));

  /* The counters of a Xavier running inference, read a second apart. The first refresh has nothing to compare. */
  const unsigned long long reads[][2] = {
      {1023223926, 148850519}, {1066626252, 355166034}, {1109386348, 561849374},
      {1155177338, 769049829}, {1200544424, 977138802},
  };
  const unsigned rates[] = {90, 21, 21, 22, 22};
  for (unsigned i = 0; i < sizeof(reads) / sizeof(*reads); ++i) {
    CHECK(set_counters(root, reads[i][0], reads[i][1]));
    gpuinfo_tegra_refresh_dynamic_info(info);
    CHECK(DYNAMIC_IS(info, gpu_util_rate, rates[i]));
    CHECK(info->gpu_util_rate_measured);
    test_now += SECOND;
  }

  /* Both counters start again from zero when full: 50 of 207 million cycles a second, up to the end of each and
   * across it. */
  unsigned long long busy = TEGRA_COUNTER_MASK - 60000000, total = TEGRA_COUNTER_MASK - 214000000;
  CHECK(set_counters(root, busy, total));
  gpuinfo_tegra_refresh_dynamic_info(info);
  for (unsigned i = 0; i < 2; ++i) {
    test_now += SECOND;
    busy = (busy + 50000000) & TEGRA_COUNTER_MASK;
    total = (total + 207000000) & TEGRA_COUNTER_MASK;
    CHECK(set_counters(root, busy, total));
    gpuinfo_tegra_refresh_dynamic_info(info);
    CHECK(DYNAMIC_IS(info, gpu_util_rate, 24));
  }
  CHECK(busy < 50000000 && total < 207000000);
  /* A GPU that stays busy has both counters go on together. */
  test_now += SECOND;
  CHECK(set_counters(root, busy + 207000000, total + 207000000));
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_IS(info, gpu_util_rate, 100));

  /* The GPU was powered off and on, or the counters were reset: they are lower than before, by an amount the time
   * gone by does not explain. The load file is used, and the next difference is good again. */
  test_now += SECOND;
  CHECK(set_counters(root, 1000000, 9000000));
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_IS(info, gpu_util_rate, 90));
  test_now += SECOND;
  CHECK(set_counters(root, 1000000 + 20700000, 9000000 + 207000000));
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_IS(info, gpu_util_rate, 10));

  /* More busy cycles than cycles: not a difference of one run of the counters. */
  test_now += SECOND;
  CHECK(set_counters(root, 500000000, 9000000 + 414000000));
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_IS(info, gpu_util_rate, 90));
  /* The counters did not move: no cycle to divide by. */
  test_now += SECOND;
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_IS(info, gpu_util_rate, 90));

  /* Powered off, the file reads "0 0" and the load file 0. The read before is not compared with the one after. */
  test_now += SECOND;
  CHECK(set_counters(root, 0, 0));
  CHECK(write_file(root, GPU "load", "0\n"));
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_IS(info, gpu_util_rate, 0));
  CHECK(write_file(root, GPU "load", "900\n"));
  test_now += SECOND;
  CHECK(set_counters(root, 500000000 + 20700000, 9000000 + 621000000));
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_IS(info, gpu_util_rate, 90));
  test_now += SECOND;
  CHECK(set_counters(root, 500000000 + 41400000, 9000000 + 828000000));
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_IS(info, gpu_util_rate, 10));

  /* Too long ago for the total counter not to have gone round. */
  test_now += TEGRA_COUNTERS_MAX_INTERVAL_NS + 1;
  CHECK(set_counters(root, 500000000 + 62100000, 9000000 + 1035000000));
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_IS(info, gpu_util_rate, 90));
  /* A device that is not monitored for a while starts over. */
  test_now += SECOND;
  gpuinfo_tegra_set_monitored(info, false);
  CHECK(set_counters(root, 500000000 + 82800000, 9000000 + 1242000000));
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_IS(info, gpu_util_rate, 90));

  /* Not two counters of 31 bits. */
  const char *const not_counters[] = {"", "12\n", "12 x\n", "-1 5\n", "1 2 3\n", "2147483648 5\n", "5 2147483648\n"};
  for (unsigned i = 0; i < sizeof(not_counters) / sizeof(*not_counters); ++i) {
    test_now += SECOND;
    CHECK(set_counters(root, 600000000, 9000000 + 1449000000));
    gpuinfo_tegra_refresh_dynamic_info(info);
    test_now += SECOND;
    CHECK(write_file(root, GPU "counters", not_counters[i]));
    gpuinfo_tegra_refresh_dynamic_info(info);
    CHECK(DYNAMIC_IS(info, gpu_util_rate, 90));
  }
  /* A kernel without the file */
  CHECK(remove_file(root, GPU "counters"));
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_IS(info, gpu_util_rate, 90));
  /* More than the 1000 per mille of the GPU is no load, and nothing else is left. */
  CHECK(write_file(root, GPU "load", "1001\n"));
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_UNSET(info, gpu_util_rate));
  CHECK(!info->gpu_util_rate_measured);
  return true;
}

static bool set_engine_loads(const char *root, const char *nvenc, const char *nvenc1, const char *nvdec,
                             const char *nvdec1) {
  return write_file(root, "platform/154c0000.nvenc/load", nvenc) &&
         write_file(root, "platform/15a80000.nvenc1/load", nvenc1) &&
         write_file(root, "platform/15480000.nvdec/load", nvdec) &&
         write_file(root, "platform/15140000.nvdec1/load", nvdec1);
}

/* The load files of the video engines only cover a short time: a refresh reports the mean of the reads since the
 * previous one. The test does the reads of the sampler thread itself, with the load it chooses for each. */
static bool video_engines_test(const char *root) {
  struct gpu_info *info = discover();
  CHECK(info);
  /* The first refresh does one read. */
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_IS(info, encoder_rate, 20) && DYNAMIC_IS(info, decoder_rate, 50));

  /* A decoder on one camera stream is idle at most reads and busy at a few, the other one is steadily at 5%. The
   * busiest one is the one with the higher mean, not the one of the highest read. */
  const char *const nvdec_reads[16] = {"0\n", "0\n", "0\n", "230\n", "0\n", "0\n", "0\n", "0\n",
                                       "0\n", "4\n", "0\n", "0\n",   "0\n", "0\n", "0\n", "0\n"};
  for (unsigned i = 0; i < 16; ++i) {
    /* The encoders: eight reads of 4 and eight of 5 per mille are 0.45%, rounded once. */
    CHECK(
        set_engine_loads(root, i % 2 ? "4\n" : "5\n", i % 2 ? "5\n" : "4\n", nvdec_reads[i], i % 2 ? "60\n" : "40\n"));
    tegra_sample_video_engines(tegra_gpu);
  }
  gpuinfo_tegra_refresh_dynamic_info(info);
  /* (234 / 16 + 50) / 2 = 32.3 per mille */
  CHECK(DYNAMIC_IS(info, decoder_rate, 3) && DYNAMIC_IS(info, decoder_busiest_engine_rate, 5));
  CHECK(DYNAMIC_IS(info, encoder_rate, 0) && DYNAMIC_IS(info, encoder_busiest_engine_rate, 0));

  /* The reads of one refresh are not those of the next: one read of new values. */
  CHECK(set_engine_loads(root, "1200\n", "1000\n", "0\n", "0\n"));
  gpuinfo_tegra_refresh_dynamic_info(info);
  /* More than 1000 per mille counts as fully busy. */
  CHECK(DYNAMIC_IS(info, encoder_rate, 100) && DYNAMIC_IS(info, encoder_busiest_engine_rate, 100));
  CHECK(DYNAMIC_IS(info, decoder_rate, 0) && DYNAMIC_IS(info, decoder_busiest_engine_rate, 0));

  /* A decoder that cannot be read may be the busy one: the decoders have no rate, the encoders keep theirs. */
  CHECK(set_engine_loads(root, "100\n", "300\n", "0\n", "busy\n"));
  for (unsigned i = 0; i < 3; ++i)
    tegra_sample_video_engines(tegra_gpu);
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_UNSET(info, decoder_rate) && DYNAMIC_UNSET(info, decoder_busiest_engine_rate));
  CHECK(DYNAMIC_IS(info, encoder_rate, 20) && DYNAMIC_IS(info, encoder_busiest_engine_rate, 30));
  /* Not a load */
  CHECK(set_engine_loads(root, "100\n", "-1\n", "0\n", "1000\n"));
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_UNSET(info, encoder_rate) && DYNAMIC_UNSET(info, encoder_busiest_engine_rate));
  /* It is back at the next refresh. */
  CHECK(set_engine_loads(root, "100\n", "300\n", "0\n", "1000\n"));
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_IS(info, encoder_rate, 20) && DYNAMIC_IS(info, decoder_rate, 50));
  return true;
}

static void wait_ms(long milliseconds) {
  const struct timespec interval = {.tv_sec = 0, .tv_nsec = milliseconds * 1000000};
  nanosleep(&interval, NULL);
}

/* Reads the sampler thread did since the last refresh, of the engine it read the least. */
static unsigned sampler_reads(void) {
  unsigned reads = UINT_MAX;
  pthread_mutex_lock(&tegra_sampler_lock);
  for (unsigned i = 0; i < tegra_gpu->encoders.count; ++i)
    if (tegra_gpu->encoders.load[i].count < reads)
      reads = tegra_gpu->encoders.load[i].count;
  for (unsigned i = 0; i < tegra_gpu->decoders.count; ++i)
    if (tegra_gpu->decoders.load[i].count < reads)
      reads = tegra_gpu->decoders.load[i].count;
  pthread_mutex_unlock(&tegra_sampler_lock);
  return reads;
}

static bool wait_for_sampler_reads(unsigned reads) {
  for (unsigned i = 0; i < 5000 && sampler_reads() < reads; ++i)
    wait_ms(1);
  return sampler_reads() >= reads;
}

/* The sampler thread itself: started by the first refresh, read from by the next ones, stopped while the device is not
 * monitored and at shutdown. */
static bool sampler_thread_test(const char *root) {
  struct gpu_info *info = discover();
  CHECK(info);
  tegra_sampler_interval_ns = 1000000;
  CHECK(!tegra_sampler_started);
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(tegra_sampler_started && !tegra_sampler_failed);
  CHECK(DYNAMIC_IS(info, encoder_rate, 20) && DYNAMIC_IS(info, decoder_rate, 50));

  /* The reads of the thread are what the next refresh reports, and it takes them all. */
  CHECK(set_engine_loads(root, "600\n", "200\n", "100\n", "100\n"));
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(wait_for_sampler_reads(8));
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_IS(info, encoder_rate, 40) && DYNAMIC_IS(info, encoder_busiest_engine_rate, 60));
  CHECK(DYNAMIC_IS(info, decoder_rate, 10) && DYNAMIC_IS(info, decoder_busiest_engine_rate, 10));

  /* Not monitored: no thread, and nothing kept of what it read. */
  CHECK(wait_for_sampler_reads(2));
  gpuinfo_tegra_set_monitored(info, false);
  CHECK(!tegra_sampler_started);
  CHECK(sampler_reads() == 0);
  wait_ms(5);
  CHECK(sampler_reads() == 0);
  /* Monitored again: the next refresh starts it. */
  gpuinfo_tegra_set_monitored(info, true);
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(tegra_sampler_started);
  CHECK(wait_for_sampler_reads(2));
  /* The shutdown of on_xavier() stops it. */
  return true;
}

/* Values that cannot be right, or files that went away, leave their field unset rather than showing a guess. */
static bool device_unreadable_test(const char *root) {
  struct gpu_info *info = discover();
  CHECK(info);

  CHECK(write_file(root, "hwmon/hwmon4/pwm1", "256\n"));
  CHECK(write_file(root, THERMAL "temp", "-1500\n"));
  /* A disabled rail has no current. */
  CHECK(remove_file(root, POWER "curr2_input"));
  /* The current clock went away: the maximum is still read. */
  CHECK(remove_file(root, DEVFREQ "cur_freq"));
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_UNSET(info, fan_speed) && DYNAMIC_IS(info, fan_rpm, 2164));
  CHECK(DYNAMIC_UNSET(info, gpu_temp));
  CHECK(DYNAMIC_UNSET(info, power_draw));
  CHECK(DYNAMIC_UNSET(info, gpu_clock_speed) && DYNAMIC_IS(info, gpu_clock_speed_max, 1377));

  /* A number that does not fit its line is not the number of its first digits. */
  CHECK(write_file(root, "hwmon/hwmon2/rpm", "0000000000000000000000000000001junk\n"));
  /* Numbers that fit neither their unit nor the field: 2^64 - 1 Hz, and 4294967296 degrees. */
  CHECK(write_file(root, DEVFREQ "max_freq", "18446744073709551615\n"));
  CHECK(write_file(root, THERMAL "temp", "4294967296000\n"));
  CHECK(write_file(root, POWER "curr2_input", "4294967295\n"));
  CHECK(write_file(root, POWER "in2_input", "4294967295\n"));
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_UNSET(info, fan_rpm));
  CHECK(DYNAMIC_UNSET(info, gpu_clock_speed_max));
  CHECK(DYNAMIC_UNSET(info, gpu_temp));
  CHECK(DYNAMIC_UNSET(info, power_draw));
  /* The largest that do */
  CHECK(write_file(root, DEVFREQ "max_freq", "4294967295499999\n"));
  CHECK(write_file(root, THERMAL "temp", "4294967295999\n"));
  CHECK(write_file(root, "hwmon/hwmon2/rpm", "4294967295"));
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_IS(info, gpu_clock_speed_max, UINT_MAX));
  CHECK(DYNAMIC_IS(info, gpu_temp, UINT_MAX));
  CHECK(DYNAMIC_IS(info, fan_rpm, UINT_MAX));

  /* A GPU whose load cannot be read is still the GPU of the system. */
  gpuinfo_tegra_shutdown();
  CHECK(remove_file(root, GPU "load") && remove_file(root, GPU "counters"));
  info = discover();
  CHECK(info);
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_UNSET(info, gpu_util_rate));
  CHECK(DYNAMIC_IS(info, fan_speed, 100 * 255 / 255) || DYNAMIC_UNSET(info, fan_speed));
  return true;
}

/* The trip points are in no order, and one that cannot be read does not hide the others. */
static bool trip_points_test(const char *root) {
  CHECK(remove_file(root, THERMAL "trip_point_0_type"));
  CHECK(write_file(root, THERMAL "trip_point_1_temp", "95000\n"));
  CHECK(write_file(root, THERMAL "trip_point_3_type", "passive\n"));
  CHECK(write_file(root, THERMAL "trip_point_3_temp", "85999\n"));
  CHECK(write_file(root, THERMAL "trip_point_4_type", "passive\n"));
  CHECK(write_file(root, THERMAL "trip_point_4_temp", "90000\n"));
  CHECK(write_file(root, THERMAL "trip_point_5_type", "critical\n"));
  CHECK(write_file(root, THERMAL "trip_point_5_temp", "105000\n"));
  CHECK(write_file(root, THERMAL "trip_point_6_type", "critical\n"));
  CHECK(write_file(root, THERMAL "trip_point_6_temp", "4294967296000\n"));
  CHECK(write_file(root, THERMAL "trip_point_7_type", "critical\n"));
  CHECK(write_file(root, THERMAL "trip_point_8_type", "passive\n"));
  CHECK(write_file(root, THERMAL "trip_point_8_temp", "-5000\n"));
  CHECK(write_file(root, THERMAL "trip_point_10_type_old", "passive\n"));
  CHECK(write_file(root, THERMAL "trip_point_10_temp", "1000\n"));
  struct gpu_info *info = discover();
  CHECK(info);
  const struct gpuinfo_static_info *static_info = &info->static_info;
  CHECK(GPUINFO_STATIC_FIELD_VALID(static_info, temperature_slowdown_threshold));
  CHECK(static_info->temperature_slowdown_threshold == 85);
  CHECK(GPUINFO_STATIC_FIELD_VALID(static_info, temperature_shutdown_threshold));
  CHECK(static_info->temperature_shutdown_threshold == 105);
  return true;
}

/* The numbers of the hwmon devices and of the thermal zones change when a driver is bound again. A value is only read
 * from a device that is still the one it was found as. */
static bool sensors_renumbered_test(const char *root) {
  struct gpu_info *info = discover();
  CHECK(info);
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_IS(info, power_draw, 23960) && DYNAMIC_IS(info, gpu_temp, 57) && DYNAMIC_IS(info, fan_rpm, 2164));

  /* hwmon3 is now another monitor with the same files, and the one of the GPU is hwmon6, on its first channel. */
  CHECK(write_file(root, POWER "name", "ina3221\n") && write_file(root, POWER "in2_label", "CV\n"));
  CHECK(write_file(root, "hwmon/hwmon6/name", "ina3221\n"));
  CHECK(write_file(root, "hwmon/hwmon6/in1_label", "GPU\n"));
  CHECK(write_file(root, "hwmon/hwmon6/in1_input", "19000\n"));
  CHECK(write_file(root, "hwmon/hwmon6/curr1_input", "64\n"));
  /* The zones of the CPU and of the GPU swapped their numbers. */
  CHECK(write_file(root, "thermal/thermal_zone0/type", "GPU-therm\n"));
  CHECK(write_file(root, THERMAL "type", "CPU-therm\n"));
  /* The tachometer is gone, and what took its number is not one. */
  CHECK(write_file(root, "hwmon/hwmon2/name", "nvme\n"));
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_IS(info, power_draw, 1216));
  CHECK(DYNAMIC_IS(info, gpu_temp, 61));
  CHECK(DYNAMIC_UNSET(info, fan_rpm) && DYNAMIC_IS(info, fan_speed, 47));

  /* No rail of the GPU any more: no power, rather than the one of another rail. */
  CHECK(write_file(root, "hwmon/hwmon6/in1_label", "SYS5V\n"));
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_UNSET(info, power_draw));
  /* It is found when it comes back. */
  CHECK(write_file(root, "hwmon/hwmon2/name", "pwm_tach\n") && write_file(root, POWER "in2_label", "GPU\n"));
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_IS(info, power_draw, 23960) && DYNAMIC_IS(info, fan_rpm, 2164));
  return true;
}

/* Another chip of nvgpu is shown by its chip name; several GPUs make one device; a system without a GPU bound to the
 * driver, or without the driver, has none. */
static bool device_other_test(const char *root) {
  CHECK(write_file(root, GPU "uevent", "DRIVER=gk20a\nOF_COMPATIBLE_0=nvidia,ga10b\n"));
  struct gpu_info *info = discover();
  CHECK(info);
  CHECK(!strcmp(info->static_info.device_name, "NVIDIA Tegra (ga10b)"));
  gpuinfo_tegra_shutdown();

  CHECK(write_file(root, GPU "uevent", "DRIVER=gk20a\n"));
  info = discover();
  CHECK(info);
  CHECK(!strcmp(info->static_info.device_name, "NVIDIA Tegra"));
  gpuinfo_tegra_shutdown();

  /* The sensors, the video engines and the memory are those of the SoC: with two GPUs, the first one by its name is
   * the one reported, whatever the order of the directory. */
  CHECK(add_gpu(root, "18000000.gv11b", "nvidia,gv11b") && add_gpu(root, "16000000.gp10b", "nvidia,gp10b"));
  info = discover();
  CHECK(info);
  CHECK(!strcmp(info->static_info.device_name, "NVIDIA Tegra (gp10b)"));
  gpuinfo_tegra_shutdown();

  /* The driver is there without a device: nothing is listed. */
  CHECK(remove_file(root, "drivers/gk20a/17000000.gv11b") && remove_file(root, "drivers/gk20a/18000000.gv11b"));
  CHECK(remove_file(root, "drivers/gk20a/16000000.gp10b"));
  LIST_HEAD(devices);
  unsigned count = 1;
  CHECK(gpuinfo_tegra_init());
  CHECK(gpuinfo_tegra_get_device_handles(&devices, &count));
  CHECK(count == 0 && list_empty(&devices) && !tegra_gpu);

  CHECK(remove_file(root, "drivers/gk20a/uevent") && remove_file(root, "drivers/gk20a/bind"));
  CHECK(remove_file(root, "drivers/gk20a/module") && remove_file(root, "drivers/gk20a"));
  CHECK(!gpuinfo_tegra_init());
  return true;
}

/* The clock of the memory, from the clock framework of Linux, else from the BPMP firmware. */
static bool memory_clock_test(const char *root) {
  struct gpu_info *info = discover();
  CHECK(info);
  /* A limit set on the clock is its maximum. */
  CHECK(write_file(root, EMC_CLK "clk_max_rate", "1866000000\n"));
  CHECK(write_file(root, EMC_BPMP "rate", "204000000\n"));
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_IS(info, mem_clock_speed, 1600) && DYNAMIC_IS(info, mem_clock_speed_max, 1866));

  /* A kernel without the debugfs of the clock framework */
  CHECK(remove_file(root, EMC_CLK "clk_rate") && remove_file(root, EMC_CLK "clk_max_rate"));
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_IS(info, mem_clock_speed, 204) && DYNAMIC_IS(info, mem_clock_speed_max, 2133));
  /* And without the power mode driver: the highest rate of the firmware */
  CHECK(remove_file(root, "nvpmodel_emc_cap/emc"));
  CHECK(write_file(root, EMC_BPMP "max_rate", "2132999999\n"));
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_IS(info, mem_clock_speed, 204) && DYNAMIC_IS(info, mem_clock_speed_max, 2133));

  /* A clock that is not set or not a number is no clock. */
  CHECK(write_file(root, EMC_BPMP "rate", "0\n") && write_file(root, EMC_BPMP "max_rate", "-1\n"));
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_UNSET(info, mem_clock_speed) && DYNAMIC_UNSET(info, mem_clock_speed_max));
  CHECK(remove_file(root, EMC_BPMP "rate") && remove_file(root, EMC_BPMP "max_rate"));
  gpuinfo_tegra_refresh_dynamic_info(info);
  CHECK(DYNAMIC_UNSET(info, mem_clock_speed) && DYNAMIC_UNSET(info, mem_clock_speed_max));
  return true;
}

static bool device_root(void) { return on_xavier(device_root_test); }
static bool memory_clock(void) { return on_xavier(memory_clock_test); }
static bool device_user(void) { return on_xavier(device_user_test); }
static bool pid_namespace(void) { return on_xavier(pid_namespace_test); }
static bool gpu_counters(void) { return on_xavier(gpu_counters_test); }
static bool video_engines(void) { return on_xavier(video_engines_test); }
static bool sampler_thread(void) { return on_xavier(sampler_thread_test); }
static bool device_unreadable(void) { return on_xavier(device_unreadable_test); }
static bool trip_points(void) { return on_xavier(trip_points_test); }
static bool sensors_renumbered(void) { return on_xavier(sensors_renumbered_test); }
static bool device_other(void) { return on_xavier(device_other_test); }

int main(int argc, char **argv) {
  const struct {
    const char *name;
    bool (*run)(void);
  } tests[] = {
      {"nvmap_clients", nvmap_clients},
      {"nvmap_incomplete", nvmap_incomplete},
      {"nvmap_client_line", nvmap_client_line},
      {"device_root", device_root},
      {"device_user", device_user},
      {"memory_clock", memory_clock},
      {"pid_namespace", pid_namespace},
      {"gpu_counters", gpu_counters},
      {"video_engines", video_engines},
      {"sampler_thread", sampler_thread},
      {"device_unreadable", device_unreadable},
      {"trip_points", trip_points},
      {"sensors_renumbered", sensors_renumbered},
      {"device_other", device_other},
  };
  for (unsigned i = 0; argc == 2 && i < sizeof(tests) / sizeof(*tests); ++i)
    if (!strcmp(argv[1], tests[i].name))
      return tests[i].run() ? EXIT_SUCCESS : EXIT_FAILURE;
  fprintf(stderr, "Unknown test case\n");
  return EXIT_FAILURE;
}
