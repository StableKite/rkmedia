// Route mixer attachment to an ALSA external control in this process only.
// All mixer enumeration, channel selection, reads and writes use libasound.
#include "check.h"
#include "rkmedia_api.h"
#include <alsa/asoundlib.h>
#include <alsa/control_external.h>

static const char *names[] = {"Mic Capture Volume", "PCM Playback Volume"};
static long levels[2][2] = {{0, 0}, {20, 100}};
static int opened, fail_write;

static void close_control(snd_ctl_ext_t *ext) {
  --opened;
  free(ext);
}

static int count_controls(snd_ctl_ext_t *ext) {
  (void)ext;
  return 2;
}

static int list_control(snd_ctl_ext_t *ext, unsigned index,
                        snd_ctl_elem_id_t *id) {
  (void)ext;
  CHECK(index < 2);
  snd_ctl_elem_id_set_interface(id, SND_CTL_ELEM_IFACE_MIXER);
  snd_ctl_elem_id_set_name(id, names[index]);
  return 0;
}

static snd_ctl_ext_key_t find_control(snd_ctl_ext_t *ext,
                                      const snd_ctl_elem_id_t *id) {
  (void)ext;
  for (unsigned i = 0; i < 2; ++i)
    if (!strcmp(snd_ctl_elem_id_get_name(id), names[i]))
      return i;
  return SND_CTL_EXT_KEY_NOT_FOUND;
}

static int attributes(snd_ctl_ext_t *ext, snd_ctl_ext_key_t key, int *type,
                      unsigned *access, unsigned *count) {
  (void)ext;
  CHECK(key < 2);
  *type = SND_CTL_ELEM_TYPE_INTEGER;
  *access = SND_CTL_EXT_ACCESS_READWRITE;
  *count = key + 1;
  return 0;
}

static int volume_range(snd_ctl_ext_t *ext, snd_ctl_ext_key_t key, long *low,
                        long *high, long *step) {
  (void)ext;
  *low = key == 0 ? -40 : 20;
  *high = *low + 80;
  *step = 1;
  return 0;
}

static int read_levels(snd_ctl_ext_t *ext, snd_ctl_ext_key_t key, long *values) {
  (void)ext;
  CHECK(key < 2);
  memcpy(values, levels[key], (key + 1) * sizeof(long));
  return 0;
}

static int write_levels(snd_ctl_ext_t *ext, snd_ctl_ext_key_t key, long *values) {
  (void)ext;
  CHECK(key < 2);
  if (fail_write)
    return -EIO;
  memcpy(levels[key], values, (key + 1) * sizeof(long));
  return 1;
}

int __wrap_snd_mixer_attach(snd_mixer_t *mixer, const char *name) {
  static const snd_ctl_ext_callback_t callbacks = {
      .close = close_control,
      .elem_count = count_controls,
      .elem_list = list_control,
      .find_elem = find_control,
      .get_attribute = attributes,
      .get_integer_info = volume_range,
      .read_integer = read_levels,
      .write_integer = write_levels,
  };
  CHECK(!strcmp(name, "null"));
  snd_ctl_ext_t *ext = calloc(1, sizeof(*ext));
  CHECK(ext);
  ext->version = SND_CTL_EXT_VERSION;
  ext->poll_fd = -1;
  ext->callback = &callbacks;
  strcpy(ext->id, "RKMedia");
  strcpy(ext->name, "RKMedia");
  strcpy(ext->longname, "RKMedia test mixer");
  strcpy(ext->driver, "RKMedia");
  strcpy(ext->mixername, "RKMedia");
  CHECK(!snd_ctl_ext_create(ext, "rkmedia_test", 0));
  ++opened;
  snd_hctl_t *hctl = NULL;
  CHECK(!snd_hctl_open_ctl(&hctl, ext->handle));
  return snd_mixer_attach_hctl(mixer, hctl);
}

int main(void) {
  char name[] = "null";
  AI_CHN_ATTR_S ai = {name, RK_SAMPLE_FMT_S16, 1, 16000, 256, AI_LAYOUT_NORMAL};
  AO_CHN_ATTR_S ao = {name, RK_SAMPLE_FMT_S16, 2, 16000, 256};
  RK_S32 volume = -1;
  CHECK(!RK_MPI_SYS_Init());
  CHECK(!RK_MPI_AI_SetChnAttr(0, &ai) && !RK_MPI_AI_EnableChn(0));
  CHECK(!RK_MPI_AO_SetChnAttr(0, &ao) && !RK_MPI_AO_EnableChn(0));
  CHECK(!RK_MPI_AI_GetVolume(0, &volume) && volume == 50);
  CHECK(!RK_MPI_AO_GetVolume(0, &volume) && volume == 50);
  for (int i = 0; i <= 100; i += 5) {
    CHECK(!RK_MPI_AI_SetVolume(0, i));
    CHECK(levels[0][0] == -40 + 80 * i / 100);
    CHECK(!RK_MPI_AI_GetVolume(0, &volume) && volume == i);
    CHECK(!RK_MPI_AO_SetVolume(0, 100 - i));
    CHECK(levels[1][0] == 100 - 80 * i / 100 && levels[1][0] == levels[1][1]);
    CHECK(!RK_MPI_AO_GetVolume(0, &volume) && volume == 100 - i);
    CHECK(!opened);
  }
  CHECK(RK_MPI_AI_SetVolume(0, -1) != 0 && RK_MPI_AO_SetVolume(0, 101) != 0);
  fail_write = 1;
  CHECK(RK_MPI_AI_SetVolume(0, 50) != 0 && RK_MPI_AO_SetVolume(0, 50) != 0);
  CHECK(!opened);
  CHECK(!RK_MPI_AI_DisableChn(0) && !RK_MPI_AO_DisableChn(0));
  return 0;
}
