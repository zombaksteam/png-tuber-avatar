/*
 * obs-pngtuber — простий PNGTuber-аватар як джерело OBS.
 *
 * Джерело малює до MAX_LAYERS шарів-спрайтів, які показуються/ховаються
 * залежно від того, чи говорить користувач (рівень звуку з вибраного
 * аудіоджерела OBS), та плавно "плавають" за синусоїдою по X і Y.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commdlg.h>

#include <obs-module.h>
#include <graphics/image-file.h>
#include <graphics/matrix4.h>
#include <util/dstr.h>
#include <util/platform.h>

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define PNGTUBER_VERSION "1.0.4"
#define PNGTUBER_URL "https://github.com/zombaksteam/png-tuber-avatar"

const char *const pngtuber_version = PNGTUBER_VERSION;

#define MAX_LAYERS 15
#define VOLUME_MAX 0.2f
#define SPECTRUM_FFT_BINS 256
#define SPECTRUM_FFT_SIZE 512
#define AUDIO_SILENCE_TIMEOUT_NS 100000000ULL
#define REBIND_INTERVAL_SEC 1.0f
#define BLINK_TICK_SEC (1.0f / 60.0f)
#define BLINK_DURATION_TICKS 12
#define BLINK_COOLDOWN_BASE_TICKS 420.0f

#if LIBOBS_API_MAJOR_VER >= 33
typedef gs_image_file_ex_t pngtuber_image_t;
#define pt_image_init(img, path) gs_image_file_ex_init((img), (path), GS_IMAGE_ALPHA_PREMULTIPLY_SRGB)
#define pt_image_free(img) gs_image_file_ex_free(img)
#define pt_image_init_texture(img) gs_image_file_ex_init_texture(img)
#define pt_image_loaded(img) ((img)->loaded)
#define pt_image_tex(img) ((img)->texture)
#define pt_image_cx(img) ((img)->cx)
#define pt_image_cy(img) ((img)->cy)
#else
typedef gs_image_file4_t pngtuber_image_t;
#define pt_image_init(img, path) gs_image_file4_init((img), (path), GS_IMAGE_ALPHA_PREMULTIPLY_SRGB)
#define pt_image_free(img) gs_image_file4_free(img)
#define pt_image_init_texture(img) gs_image_file4_init_texture(img)
#define pt_image_loaded(img) ((img)->image3.image2.image.loaded)
#define pt_image_tex(img) ((img)->image3.image2.image.texture)
#define pt_image_cx(img) ((img)->image3.image2.image.cx)
#define pt_image_cy(img) ((img)->image3.image2.image.cy)
#endif

#define T(s) obs_module_text(s)
#define LOG(level, fmt, ...) blog(level, "[pngtuber] " fmt, ##__VA_ARGS__)

#define TWO_PI 6.283185307179586
#define DEG_TO_RAD 0.017453292519943295f
#define M_PI_F 3.14159265358979323846f
#define SIM_TICK_SEC (1.0f / 60.0f)

enum layer_vis_talk {
	VIS_TALK_ALWAYS = 0,
	VIS_TALK_SPEAKING = 1,
	VIS_TALK_SILENT = 2,
	VIS_TALK_HIDDEN = 3,
};

enum layer_vis_blink {
	VIS_BLINK_ALWAYS = 0,
	VIS_BLINK_OPEN = 1,
	VIS_BLINK_CLOSED = 2,
};

struct layer {
	bool enabled;
	char *path;
	pngtuber_image_t image;
	bool image_loaded;

	int parent; /* -1 = немає, інакше індекс 0..MAX_LAYERS-1 */
	float x, y;
	float pivot_x, pivot_y;
	int z;
	int vis_talk;
	int vis_blink;

	float x_freq, x_amp;
	float y_freq, y_amp;

	float drag_speed; /* 0..30: плавність (відставання) руху */
	bool ignore_bounce;
	float rot_drag; /* -100..100: сила інерційного повороту від руху по Y */
	float rot_min;  /* -180..0: максимум повороту проти годинникової стрілки */
	float rot_max;  /* 0..180: максимум повороту за годинниковою стрілкою */
	float squash;   /* -30..30: стиснення/розтягування від руху по Y */

	/* Стан симуляції (60 Гц, потік tick/render) */
	bool sim_init;
	float sim_drag_x, sim_drag_y;
	float sim_rot_rad;
	float sim_scale_x, sim_scale_y;
};

struct pngtuber {
	obs_source_t *source;

	/* Конфігурація шарів. Змінюється лише всередині obs_enter_graphics(),
	 * тому render (який завжди в графічному контексті) читає її без locks. */
	struct layer layers[MAX_LAYERS];
	uint32_t width, height;
	bool show_meter;

	/* Проміжна текстура розміром з полотно: все, що за її межами, обрізається */
	gs_texrender_t *texrender;

	/* Аудіо */
	SRWLOCK bind_lock;
	char *mic_name;
	obs_weak_source_t *mic_weak;
	float rebind_timer;

	SRWLOCK peak_lock;
	float spectrum_vol;
	uint64_t last_audio_ns;

	/* Стан 512-точкового FFT (використовується в audio_capture_cb, скидається після unbind) */
	float hann_win[SPECTRUM_FFT_SIZE];
	float fft_buf_l[SPECTRUM_FFT_SIZE * 2];
	float fft_buf_r[SPECTRUM_FFT_SIZE * 2];
	int fft_pos;

	float volume_limit; /* 0..0.2: поріг активації голосу (зелена шкала) */
	float sense_limit;  /* 0..1.0: поріг спаду чутливості (блакитна шкала) */

	int blink_chance; /* 1..300: шанс 1 з N за тік (60 Гц) */
	int blink_speed;  /* 0..20: як у PNGTuber-Plus */

	float bounce_strength; /* 0..500: імпульс підскоку на початку фрази */
	float bounce_gravity;  /* 0..3000: гравітація повернення вниз */

	/* Стан (тільки графічний/tick потік) */
	float volume;             /* 0..0.2+: поточна гучність (зелена шкала) */
	float volume_sensitivity; /* 0..1.0: інерційна чутливість (блакитна шкала) */
	bool talking;
	double time;

	float bounce_y;
	float bounce_vel;
	float sim_accum;

	struct vec2 world_pivot[MAX_LAYERS];
	struct matrix4 world_draw_mat[MAX_LAYERS];
	bool layer_visible[MAX_LAYERS];

	bool blinking;
	int blink_tick;
	float blink_accum;
	uint32_t rng_state;
};

/* ------------------------------------------------------------------------- */
/* Імена налаштувань                                                         */

static void layer_key(char *buf, size_t size, int i, const char *field)
{
	if (field)
		snprintf(buf, size, "layer%d_%s", i + 1, field);
	else
		snprintf(buf, size, "layer%d", i + 1);
}

/* ------------------------------------------------------------------------- */
/* Аудіо                                                                     */

static void smb_fft(float *buf, int n, int sign)
{
	int log_n = 0;
	for (int tmp = n; tmp > 1; tmp >>= 1)
		log_n++;

	for (int i = 2; i < 2 * n - 2; i += 2) {
		int j = 0;
		for (int bitm = 2; bitm < 2 * n; bitm <<= 1) {
			if (i & bitm)
				j++;
			j <<= 1;
		}
		if (i < j) {
			float t0 = buf[i];
			float t1 = buf[i + 1];
			buf[i] = buf[j];
			buf[i + 1] = buf[j + 1];
			buf[j] = t0;
			buf[j + 1] = t1;
		}
	}

	for (int k = 0, le = 2; k < log_n; k++) {
		le <<= 1;
		int le2 = le >> 1;
		float ur = 1.0f;
		float ui = 0.0f;
		float arg = M_PI_F / (float)(le2 >> 1);
		float wr = cosf(arg);
		float wi = (float)sign * sinf(arg);

		for (int j = 0; j < le2; j += 2) {
			for (int i = j; i < 2 * n; i += le) {
				float *p1r = buf + i;
				float *p1i = p1r + 1;
				float *p2r = p1r + le2;
				float *p2i = p2r + 1;

				float tr = *p2r * ur - *p2i * ui;
				float ti = *p2r * ui + *p2i * ur;
				*p2r = *p1r - tr;
				*p2i = *p1i - ti;
				*p1r += tr;
				*p1i += ti;
			}
			float tr = ur * wr - ui * wi;
			ui = ur * wi + ui * wr;
			ur = tr;
		}
	}
}

static void audio_capture_cb(void *param, obs_source_t *source, const struct audio_data *audio, bool muted)
{
	struct pngtuber *ctx = param;
	UNUSED_PARAMETER(source);

	if (muted || !audio || audio->frames == 0) {
		ctx->fft_pos = 0;
		AcquireSRWLockExclusive(&ctx->peak_lock);
		ctx->spectrum_vol = 0.0f;
		ctx->last_audio_ns = os_gettime_ns();
		ReleaseSRWLockExclusive(&ctx->peak_lock);
		return;
	}

	audio_t *ao = obs_get_audio();
	size_t channels = ao ? audio_output_get_channels(ao) : 0;
	uint32_t sample_rate = ao ? audio_output_get_sample_rate(ao) : 48000;
	if (sample_rate == 0)
		sample_rate = 48000;

	const float *ch_l = (channels >= 1) ? (const float *)audio->data[0] : NULL;
	const float *ch_r = (channels >= 2 && audio->data[1]) ? (const float *)audio->data[1] : ch_l;
	if (!ch_l) {
		ctx->fft_pos = 0;
		AcquireSRWLockExclusive(&ctx->peak_lock);
		ctx->spectrum_vol = 0.0f;
		ctx->last_audio_ns = os_gettime_ns();
		ReleaseSRWLockExclusive(&ctx->peak_lock);
		return;
	}

	float latest_vol = 0.0f;
	bool has_vol = false;
	uint32_t offset = 0;

	while (offset < audio->frames) {
		int to_fill = SPECTRUM_FFT_SIZE - ctx->fft_pos;
		uint32_t remain = audio->frames - offset;
		if ((uint32_t)to_fill > remain)
			to_fill = (int)remain;

		for (int i = 0; i < to_fill; i++) {
			int pos = ctx->fft_pos + i;
			float w = ctx->hann_win[pos];
			ctx->fft_buf_l[pos * 2] = w * ch_l[offset + (uint32_t)i];
			ctx->fft_buf_l[pos * 2 + 1] = 0.0f;
			if (ch_r != ch_l) {
				ctx->fft_buf_r[pos * 2] = w * ch_r[offset + (uint32_t)i];
				ctx->fft_buf_r[pos * 2 + 1] = 0.0f;
			}
		}

		ctx->fft_pos += to_fill;
		offset += (uint32_t)to_fill;

		if (ctx->fft_pos == SPECTRUM_FFT_SIZE) {
			smb_fft(ctx->fft_buf_l, SPECTRUM_FFT_SIZE, -1);
			if (ch_r != ch_l)
				smb_fft(ctx->fft_buf_r, SPECTRUM_FFT_SIZE, -1);

			float nyquist = (float)sample_rate * 0.5f;
			int begin_pos = (int)(20.0f * (float)SPECTRUM_FFT_BINS / nyquist);
			int end_pos = (int)(20000.0f * (float)SPECTRUM_FFT_BINS / nyquist);
			if (begin_pos < 0)
				begin_pos = 0;
			if (begin_pos > SPECTRUM_FFT_BINS - 1)
				begin_pos = SPECTRUM_FFT_BINS - 1;
			if (end_pos < begin_pos)
				end_pos = begin_pos;
			if (end_pos > SPECTRUM_FFT_BINS - 1)
				end_pos = SPECTRUM_FFT_BINS - 1;

			float max_l = 0.0f;
			float max_r = 0.0f;
			for (int k = begin_pos; k <= end_pos; k++) {
				float rel = ctx->fft_buf_l[k * 2];
				float iml = ctx->fft_buf_l[k * 2 + 1];
				float ml = sqrtf(rel * rel + iml * iml) / (float)SPECTRUM_FFT_BINS;
				if (ml > max_l)
					max_l = ml;

				if (ch_r != ch_l) {
					float rer = ctx->fft_buf_r[k * 2];
					float imr = ctx->fft_buf_r[k * 2 + 1];
					float mr = sqrtf(rer * rer + imr * imr) / (float)SPECTRUM_FFT_BINS;
					if (mr > max_r)
						max_r = mr;
				}
			}
			if (ch_r == ch_l)
				max_r = max_l;

			latest_vol = sqrtf(max_l * max_l + max_r * max_r);
			has_vol = true;
			ctx->fft_pos = 0;
		}
	}

	AcquireSRWLockExclusive(&ctx->peak_lock);
	ctx->last_audio_ns = os_gettime_ns();
	if (has_vol)
		ctx->spectrum_vol = isfinite(latest_vol) ? latest_vol : 0.0f;
	ReleaseSRWLockExclusive(&ctx->peak_lock);
}

/* Викликати під bind_lock */
static void unbind_mic_locked(struct pngtuber *ctx)
{
	if (!ctx->mic_weak)
		return;
	obs_source_t *src = obs_weak_source_get_source(ctx->mic_weak);
	if (src) {
		obs_source_remove_audio_capture_callback(src, audio_capture_cb, ctx);
		obs_source_release(src);
	}
	obs_weak_source_release(ctx->mic_weak);
	ctx->mic_weak = NULL;

	ctx->fft_pos = 0;
	AcquireSRWLockExclusive(&ctx->peak_lock);
	ctx->spectrum_vol = 0.0f;
	ctx->last_audio_ns = 0;
	ReleaseSRWLockExclusive(&ctx->peak_lock);
}

/* Викликати під bind_lock */
static void try_bind_mic_locked(struct pngtuber *ctx)
{
	if (ctx->mic_weak) {
		/* Перевіряємо, що джерело досі живе */
		obs_source_t *src = obs_weak_source_get_source(ctx->mic_weak);
		if (src) {
			obs_source_release(src);
			return;
		}
		obs_weak_source_release(ctx->mic_weak);
		ctx->mic_weak = NULL;

		ctx->fft_pos = 0;
		AcquireSRWLockExclusive(&ctx->peak_lock);
		ctx->spectrum_vol = 0.0f;
		ctx->last_audio_ns = 0;
		ReleaseSRWLockExclusive(&ctx->peak_lock);
	}

	if (!ctx->mic_name || !*ctx->mic_name)
		return;

	obs_source_t *src = obs_get_source_by_name(ctx->mic_name);
	if (!src)
		return;

	if (src != ctx->source && (obs_source_get_output_flags(src) & OBS_SOURCE_AUDIO)) {
		obs_source_add_audio_capture_callback(src, audio_capture_cb, ctx);
		ctx->mic_weak = obs_source_get_weak_source(src);
		LOG(LOG_INFO, "'%s': підключено аудіоджерело '%s'", obs_source_get_name(ctx->source), ctx->mic_name);
	}
	obs_source_release(src);
}

static void set_mic_name(struct pngtuber *ctx, const char *name)
{
	if (!name)
		name = "";
	AcquireSRWLockExclusive(&ctx->bind_lock);
	if (!ctx->mic_name || strcmp(ctx->mic_name, name) != 0) {
		unbind_mic_locked(ctx);
		bfree(ctx->mic_name);
		ctx->mic_name = bstrdup(name);
		try_bind_mic_locked(ctx);
	}
	ReleaseSRWLockExclusive(&ctx->bind_lock);
}

/* ------------------------------------------------------------------------- */
/* Шари                                                                      */

/* Повинно викликатися всередині obs_enter_graphics() */
static void layer_free_image(struct layer *l)
{
	if (l->image_loaded) {
		pt_image_free(&l->image);
		l->image_loaded = false;
	}
	memset(&l->image, 0, sizeof(l->image));
}

static void layer_set_path(struct layer *l, const char *path)
{
	if (!path)
		path = "";
	if (l->path && strcmp(l->path, path) == 0)
		return;

	/* Декодуємо картинку поза графічним контекстом */
	pngtuber_image_t img;
	memset(&img, 0, sizeof(img));
	bool ok = false;
	if (*path) {
		pt_image_init(&img, path);
		ok = pt_image_loaded(&img);
		if (!ok)
			LOG(LOG_WARNING, "не вдалося завантажити '%s'", path);
	}

	obs_enter_graphics();
	layer_free_image(l);
	if (ok) {
		pt_image_init_texture(&img);
		l->image = img;
		l->image_loaded = true;
	} else if (*path) {
		pt_image_free(&img);
	}
	obs_leave_graphics();

	bfree(l->path);
	l->path = bstrdup(path);
}

/* ------------------------------------------------------------------------- */
/* obs_source_info callbacks                                                 */

static const char *pngtuber_get_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return T("PNGTuberAvatar");
}

static void step_physics(struct pngtuber *ctx, bool advance_sim);

static void pngtuber_update(void *data, obs_data_t *settings)
{
	struct pngtuber *ctx = data;
	char key[64];

	/* Спочатку картинки (вони самі входять у графічний контекст) */
	for (int i = 0; i < MAX_LAYERS; i++) {
		layer_key(key, sizeof(key), i, "file");
		layer_set_path(&ctx->layers[i], obs_data_get_string(settings, key));
	}

	obs_enter_graphics();
	long long w_in = obs_data_get_int(settings, "width");
	long long h_in = obs_data_get_int(settings, "height");
	if (w_in < 16)
		w_in = 16;
	if (w_in > 8192)
		w_in = 8192;
	if (h_in < 16)
		h_in = 16;
	if (h_in > 8192)
		h_in = 8192;
	ctx->width = (uint32_t)w_in;
	ctx->height = (uint32_t)h_in;
	ctx->show_meter = obs_data_get_bool(settings, "show_meter");

	for (int i = 0; i < MAX_LAYERS; i++) {
		struct layer *l = &ctx->layers[i];

		layer_key(key, sizeof(key), i, NULL);
		l->enabled = obs_data_get_bool(settings, key);

		layer_key(key, sizeof(key), i, "parent");
		int new_parent = (int)obs_data_get_int(settings, key) - 1;
		if (new_parent < -1 || new_parent >= MAX_LAYERS || new_parent == i)
			new_parent = -1;

		layer_key(key, sizeof(key), i, "x");
		float new_x = (float)obs_data_get_int(settings, key);
		layer_key(key, sizeof(key), i, "y");
		float new_y = (float)obs_data_get_int(settings, key);
		layer_key(key, sizeof(key), i, "px");
		float new_px = (float)obs_data_get_int(settings, key);
		layer_key(key, sizeof(key), i, "py");
		float new_py = (float)obs_data_get_int(settings, key);

		if (l->parent != new_parent || l->x != new_x || l->y != new_y || l->pivot_x != new_px ||
		    l->pivot_y != new_py) {
			l->sim_init = false;
		}
		l->parent = new_parent;
		l->x = new_x;
		l->y = new_y;
		l->pivot_x = new_px;
		l->pivot_y = new_py;

		layer_key(key, sizeof(key), i, "z");
		l->z = (int)obs_data_get_int(settings, key);

		char key_talk[64], key_blink[64], key_old[64];
		layer_key(key_talk, sizeof(key_talk), i, "vis_talk");
		layer_key(key_blink, sizeof(key_blink), i, "vis_blink");
		layer_key(key_old, sizeof(key_old), i, "vis");
		if (!obs_data_has_user_value(settings, key_talk) && !obs_data_has_user_value(settings, key_blink) &&
		    obs_data_has_user_value(settings, key_old)) {
			int old_v = (int)obs_data_get_int(settings, key_old);
			int vt = VIS_TALK_ALWAYS, vb = VIS_BLINK_ALWAYS;
			if (old_v == 0) {
				vt = VIS_TALK_HIDDEN;
			} else if (old_v == 2) {
				vt = VIS_TALK_SPEAKING;
				vb = VIS_BLINK_OPEN;
			} else if (old_v == 3) {
				vt = VIS_TALK_SILENT;
				vb = VIS_BLINK_OPEN;
			} else if (old_v == 4) {
				vt = VIS_TALK_SPEAKING;
				vb = VIS_BLINK_CLOSED;
			} else if (old_v == 5) {
				vt = VIS_TALK_SILENT;
				vb = VIS_BLINK_CLOSED;
			}
			obs_data_set_int(settings, key_talk, vt);
			obs_data_set_int(settings, key_blink, vb);
			obs_data_erase(settings, key_old);
		}
		l->vis_talk = (int)obs_data_get_int(settings, key_talk);
		l->vis_blink = (int)obs_data_get_int(settings, key_blink);

		layer_key(key, sizeof(key), i, "drag");
		l->drag_speed = (float)obs_data_get_double(settings, key);
		if (l->drag_speed < 0.0f)
			l->drag_speed = 0.0f;

		layer_key(key, sizeof(key), i, "ignore_bounce");
		l->ignore_bounce = obs_data_get_bool(settings, key);

		layer_key(key, sizeof(key), i, "xfreq");
		l->x_freq = (float)obs_data_get_double(settings, key);
		layer_key(key, sizeof(key), i, "xamp");
		l->x_amp = (float)obs_data_get_double(settings, key);
		layer_key(key, sizeof(key), i, "yfreq");
		l->y_freq = (float)obs_data_get_double(settings, key);
		layer_key(key, sizeof(key), i, "yamp");
		l->y_amp = (float)obs_data_get_double(settings, key);

		layer_key(key, sizeof(key), i, "rdrag");
		l->rot_drag = (float)obs_data_get_double(settings, key);

		layer_key(key, sizeof(key), i, "rmin");
		float rmin = (float)obs_data_get_double(settings, key);
		layer_key(key, sizeof(key), i, "rmax");
		float rmax = (float)obs_data_get_double(settings, key);
		if (rmin > rmax) {
			float t = rmin;
			rmin = rmax;
			rmax = t;
		}
		l->rot_min = rmin;
		l->rot_max = rmax;

		layer_key(key, sizeof(key), i, "squash");
		float sq = (float)obs_data_get_double(settings, key);
		if (sq < -30.0f)
			sq = -30.0f;
		if (sq > 30.0f)
			sq = 30.0f;
		l->squash = sq;
	}

	float vl = (float)obs_data_get_double(settings, "volume_limit");
	if (vl < 0.0f)
		vl = 0.0f;
	if (vl > VOLUME_MAX)
		vl = VOLUME_MAX;
	ctx->volume_limit = vl;

	float sl = (float)obs_data_get_double(settings, "sense_limit");
	if (sl < 0.0f)
		sl = 0.0f;
	if (sl > 1.0f)
		sl = 1.0f;
	ctx->sense_limit = sl;

	int bc = (int)obs_data_get_int(settings, "blink_chance");
	if (bc < 1)
		bc = 1;
	if (bc > 300)
		bc = 300;
	ctx->blink_chance = bc;

	int bs = (int)obs_data_get_int(settings, "blink_speed");
	if (bs < 0)
		bs = 0;
	if (bs > 20)
		bs = 20;
	ctx->blink_speed = bs;

	float bounce = (float)obs_data_get_int(settings, "bounce");
	if (bounce < 0.0f)
		bounce = 0.0f;
	if (bounce > 500.0f)
		bounce = 500.0f;
	ctx->bounce_strength = bounce;

	float gravity = (float)obs_data_get_int(settings, "gravity");
	if (gravity < 0.0f)
		gravity = 0.0f;
	if (gravity > 3000.0f)
		gravity = 3000.0f;
	ctx->bounce_gravity = gravity;
	if (ctx->bounce_gravity <= 0.0f) {
		ctx->bounce_y = 0.0f;
		ctx->bounce_vel = 0.0f;
	}
	step_physics(ctx, false);
	obs_leave_graphics();

	set_mic_name(ctx, obs_data_get_string(settings, "mic_source"));
}

static void *pngtuber_create(obs_data_t *settings, obs_source_t *source)
{
	struct pngtuber *ctx = bzalloc(sizeof(struct pngtuber));
	ctx->source = source;
	InitializeSRWLock(&ctx->bind_lock);
	InitializeSRWLock(&ctx->peak_lock);
	ctx->blink_chance = 200;
	ctx->sim_accum = SIM_TICK_SEC;
	ctx->rng_state = (uint32_t)(GetTickCount64() ^ (uintptr_t)ctx);
	if (ctx->rng_state == 0)
		ctx->rng_state = 0x12345678u;
	for (int i = 0; i < SPECTRUM_FFT_SIZE; i++) {
		ctx->hann_win[i] = -0.5f * cosf((float)(TWO_PI * (double)i / (double)SPECTRUM_FFT_SIZE)) + 0.5f;
	}
	for (int i = 0; i < MAX_LAYERS; i++)
		ctx->layers[i].parent = -1;

	pngtuber_update(ctx, settings);
	return ctx;
}

static void pngtuber_destroy(void *data)
{
	struct pngtuber *ctx = data;

	AcquireSRWLockExclusive(&ctx->bind_lock);
	unbind_mic_locked(ctx);
	bfree(ctx->mic_name);
	ctx->mic_name = NULL;
	ReleaseSRWLockExclusive(&ctx->bind_lock);

	obs_enter_graphics();
	for (int i = 0; i < MAX_LAYERS; i++)
		layer_free_image(&ctx->layers[i]);
	gs_texrender_destroy(ctx->texrender);
	ctx->texrender = NULL;
	obs_leave_graphics();

	for (int i = 0; i < MAX_LAYERS; i++)
		bfree(ctx->layers[i].path);

	bfree(ctx);
}

static uint32_t pngtuber_get_width(void *data)
{
	struct pngtuber *ctx = data;
	return ctx->width;
}

static uint32_t pngtuber_get_height(void *data)
{
	struct pngtuber *ctx = data;
	return ctx->height;
}

static bool layer_visible_self(const struct pngtuber *ctx, const struct layer *l)
{
	if (!l->enabled || !l->image_loaded)
		return false;

	switch (l->vis_talk) {
	case VIS_TALK_ALWAYS:
		break;
	case VIS_TALK_SPEAKING:
		if (!ctx->talking)
			return false;
		break;
	case VIS_TALK_SILENT:
		if (ctx->talking)
			return false;
		break;
	default:
		return false;
	}

	switch (l->vis_blink) {
	case VIS_BLINK_ALWAYS:
		return true;
	case VIS_BLINK_OPEN:
		return !ctx->blinking;
	case VIS_BLINK_CLOSED:
		return ctx->blinking;
	default:
		return false;
	}
}

struct xform2d {
	float a, b, c, d, tx, ty;
};

static struct xform2d xform2d_mul(struct xform2d m1, struct xform2d m2)
{
	struct xform2d out = {
		m1.a * m2.a + m1.c * m2.b,
		m1.b * m2.a + m1.d * m2.b,
		m1.a * m2.c + m1.c * m2.d,
		m1.b * m2.c + m1.d * m2.d,
		m1.a * m2.tx + m1.c * m2.ty + m1.tx,
		m1.b * m2.tx + m1.d * m2.ty + m1.ty,
	};
	return out;
}

/* Один крок фізики (60 Гц, як у PNGTuber-Plus):
 * підскок при початку розмови, інерційний drag, rotationalDrag та squash
 * з повним успадкуванням матриці (позиція + поворот + масштаб) від батька. */
static void step_physics(struct pngtuber *ctx, bool advance_sim)
{
	float bounce_change = 0.0f;
	if (advance_sim) {
		float prev_bounce = ctx->bounce_y;
		if (ctx->bounce_gravity <= 0.0f) {
			ctx->bounce_y = 0.0f;
			ctx->bounce_vel = 0.0f;
		} else {
			ctx->bounce_y += ctx->bounce_vel * SIM_TICK_SEC;
			if (ctx->bounce_y > 0.0f) {
				ctx->bounce_y = 0.0f;
				ctx->bounce_vel = 0.0f;
			} else if (ctx->bounce_y < 0.0f || ctx->bounce_vel < 0.0f) {
				ctx->bounce_vel += ctx->bounce_gravity * SIM_TICK_SEC;
			}
		}
		bounce_change = prev_bounce - ctx->bounce_y;
	}

	struct xform2d child_space[MAX_LAYERS];
	bool done[MAX_LAYERS] = {0};

	for (int i = 0; i < MAX_LAYERS; i++) {
		if (done[i])
			continue;

		/* Будуємо ланцюжок до кореня (із захистом від циклів) */
		int chain[MAX_LAYERS];
		int n = 0;
		int cur = i;
		bool in_chain[MAX_LAYERS] = {0};
		while (cur >= 0 && !done[cur] && !in_chain[cur] && n < MAX_LAYERS) {
			in_chain[cur] = true;
			chain[n++] = cur;
			cur = ctx->layers[cur].parent;
		}
		bool cyclic = cur >= 0 && in_chain[cur];

		/* Йдемо від кореня до листя */
		for (int k = n - 1; k >= 0; k--) {
			int idx = chain[k];
			struct layer *l = &ctx->layers[idx];

			float ox = 0.0f, oy = 0.0f;
			if (l->x_amp != 0.0f && l->x_freq != 0.0f)
				ox = l->x_amp * (float)sin(TWO_PI * l->x_freq * ctx->time);
			if (l->y_amp != 0.0f && l->y_freq != 0.0f)
				oy = l->y_amp * (float)sin(TWO_PI * l->y_freq * ctx->time);

			struct xform2d parent_xf = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, ctx->bounce_y};
			int p = l->parent;
			if (p >= 0 && !(cyclic && k == n - 1) && done[p])
				parent_xf = child_space[p];

			/* Цільова позиція точки опори (wob) у світі */
			float lx = l->x + ox + l->pivot_x;
			float ly = l->y + oy + l->pivot_y;
			float target_px = parent_xf.a * lx + parent_xf.c * ly + parent_xf.tx;
			float target_py = parent_xf.b * lx + parent_xf.d * ly + parent_xf.ty;

			if (!l->sim_init) {
				l->sim_drag_x = target_px;
				l->sim_drag_y = target_py;
				l->sim_rot_rad = 0.0f;
				l->sim_scale_x = 1.0f;
				l->sim_scale_y = 1.0f;
				l->sim_init = true;
			} else if (advance_sim) {
				float prev_drag_y = l->sim_drag_y;

				if (l->drag_speed <= 0.0f) {
					l->sim_drag_x = target_px;
					l->sim_drag_y = target_py;
				} else {
					float d = l->drag_speed > 1.0f ? (1.0f / l->drag_speed) : 1.0f;
					l->sim_drag_x += (target_px - l->sim_drag_x) * d;
					l->sim_drag_y += (target_py - l->sim_drag_y) * d;
				}

				/* Вертикальна швидкість -> інерційний поворот у межах [rot_min, rot_max] */
				float glob_y = prev_drag_y;
				if (l->ignore_bounce)
					glob_y -= bounce_change;
				float length = glob_y - l->sim_drag_y;

				float target_deg = length * l->rot_drag;
				if (target_deg < l->rot_min)
					target_deg = l->rot_min;
				if (target_deg > l->rot_max)
					target_deg = l->rot_max;

				float target_rad = target_deg * DEG_TO_RAD;
				float diff = target_rad - l->sim_rot_rad;
				if (!isfinite(diff)) {
					diff = 0.0f;
					l->sim_rot_rad = 0.0f;
				} else {
					diff = fmodf(diff + M_PI_F, (float)TWO_PI);
					if (diff < 0.0f)
						diff += (float)TWO_PI;
					diff -= M_PI_F;
				}
				l->sim_rot_rad += diff * 0.25f;

				/* Squash (stretch у PNGTuber-Plus) */
				float yvel = length * l->squash * 0.01f;
				if (yvel < -0.9f)
					yvel = -0.9f;
				if (yvel > 0.9f)
					yvel = 0.9f;
				float target_sx = 1.0f - yvel;
				float target_sy = 1.0f + yvel;
				l->sim_scale_x += (target_sx - l->sim_scale_x) * 0.5f;
				l->sim_scale_y += (target_sy - l->sim_scale_y) * 0.5f;
			}

			ctx->world_pivot[idx].x = l->sim_drag_x;
			ctx->world_pivot[idx].y = l->sim_drag_y;

			/* DragOrigin у світі: успадковує поворот/масштаб батька, але позиція = sim_drag */
			struct xform2d drag_xf = {
				parent_xf.a, parent_xf.b, parent_xf.c, parent_xf.d, l->sim_drag_x, l->sim_drag_y,
			};
			float cw = cosf(l->sim_rot_rad), sw = sinf(l->sim_rot_rad);
			struct xform2d local_rs = {
				cw * l->sim_scale_x,
				sw * l->sim_scale_x,
				-sw * l->sim_scale_y,
				cw * l->sim_scale_y,
				0.0f,
				0.0f,
			};
			struct xform2d sprite_xf = xform2d_mul(drag_xf, local_rs);
			struct xform2d t_inv = {1.0f, 0.0f, 0.0f, 1.0f, -l->pivot_x, -l->pivot_y};
			struct xform2d draw_xf = xform2d_mul(sprite_xf, t_inv);

			child_space[idx] = draw_xf;
			vec4_set(&ctx->world_draw_mat[idx].x, draw_xf.a, draw_xf.b, 0.0f, 0.0f);
			vec4_set(&ctx->world_draw_mat[idx].y, draw_xf.c, draw_xf.d, 0.0f, 0.0f);
			vec4_set(&ctx->world_draw_mat[idx].z, 0.0f, 0.0f, 1.0f, 0.0f);
			vec4_set(&ctx->world_draw_mat[idx].t, draw_xf.tx, draw_xf.ty, 0.0f, 1.0f);

			ctx->layer_visible[idx] = layer_visible_self(ctx, l);
			done[idx] = true;
		}
	}
}

static void pngtuber_tick(void *data, float seconds)
{
	struct pngtuber *ctx = data;

	if (!isfinite(seconds) || seconds < 0.0f)
		seconds = 0.0f;
	if (seconds > 0.5f)
		seconds = 0.5f;

	ctx->time += seconds;
	/* щоб sin() не втрачав точність за дуже довгий ефір */
	if (ctx->time > 86400.0)
		ctx->time -= 86400.0;

	/* Періодично намагаємося (пере)підключити мікрофон: джерело могло
	 * з'явитися пізніше або бути перестворене. */
	ctx->rebind_timer -= seconds;
	if (ctx->rebind_timer <= 0.0f) {
		ctx->rebind_timer = REBIND_INTERVAL_SEC;
		AcquireSRWLockExclusive(&ctx->bind_lock);
		try_bind_mic_locked(ctx);
		ReleaseSRWLockExclusive(&ctx->bind_lock);
	}

	AcquireSRWLockExclusive(&ctx->peak_lock);
	float vol = ctx->spectrum_vol;
	uint64_t last_ns = ctx->last_audio_ns;
	ReleaseSRWLockExclusive(&ctx->peak_lock);

	uint64_t now_ns = os_gettime_ns();
	if (last_ns == 0 || (now_ns > last_ns && (now_ns - last_ns) > AUDIO_SILENCE_TIMEOUT_NS))
		vol = 0.0f;

	/* Нижня шкала (зелена, 0..0.2): точний спектр як у PNGTuber-Plus */
	ctx->volume = vol;

	/* Верхня шкала (блакитна, 0..1): точна формула PNGTuber-Plus */
	float sens_decay = seconds * 2.0f;
	if (sens_decay > 1.0f)
		sens_decay = 1.0f;
	ctx->volume_sensitivity += (0.0f - ctx->volume_sensitivity) * sens_decay;

	if (ctx->volume > ctx->volume_limit)
		ctx->volume_sensitivity = 1.0f;

	bool was_talking = ctx->talking;
	ctx->talking = (ctx->volume_sensitivity > ctx->sense_limit);

	/* Початок фрази -> підскок аватара (onSpeak у PNGTuber-Plus) */
	if (!was_talking && ctx->talking && ctx->bounce_y > -16.0f && ctx->bounce_strength > 0.0f &&
	    ctx->bounce_gravity > 0.0f)
		ctx->bounce_vel = -ctx->bounce_strength;

	/* Годинник кліпання очей (фіксовані 60 Гц, як у PNGTuber-Plus) */
	ctx->blink_accum += seconds;
	if (ctx->blink_accum > 0.25f)
		ctx->blink_accum = 0.25f;

	float cooldown_ticks = ctx->blink_speed > 0
				       ? BLINK_COOLDOWN_BASE_TICKS / (float)ctx->blink_speed
				       : 0.0f;

	while (ctx->blink_accum >= BLINK_TICK_SEC) {
		ctx->blink_accum -= BLINK_TICK_SEC;
		ctx->blink_tick++;

		if (ctx->blink_tick == 0) {
			ctx->blinking = false;
			/* xorshift32: шанс 25% на швидке повторне кліпання */
			uint32_t x = ctx->rng_state;
			x ^= x << 13;
			x ^= x >> 17;
			x ^= x << 5;
			ctx->rng_state = x;
			if ((x & 3u) == 0u)
				ctx->blink_tick = (int)cooldown_ticks + 1;
		}

		if ((float)ctx->blink_tick > cooldown_ticks && ctx->blink_chance > 0) {
			uint32_t x = ctx->rng_state;
			x ^= x << 13;
			x ^= x >> 17;
			x ^= x << 5;
			ctx->rng_state = x;
			if ((x % (uint32_t)ctx->blink_chance) == 0u) {
				ctx->blinking = true;
				ctx->blink_tick = -BLINK_DURATION_TICKS;
			}
		}
	}

	/* Фізика руху і повороту на фіксованих 60 Гц (без джиттеру при 60 FPS OBS) */
	if (seconds >= 0.014f && seconds <= 0.019f) {
		ctx->sim_accum = 0.0f;
		step_physics(ctx, true);
	} else {
		ctx->sim_accum += seconds;
		if (ctx->sim_accum > 0.25f)
			ctx->sim_accum = 0.25f;

		bool stepped = false;
		while (ctx->sim_accum >= SIM_TICK_SEC) {
			ctx->sim_accum -= SIM_TICK_SEC;
			step_physics(ctx, true);
			stepped = true;
		}
		if (!stepped)
			step_physics(ctx, false);
	}
}

static void draw_rect(gs_effect_t *solid, gs_eparam_t *color_param, float x, float y, float w, float h, uint32_t rgba)
{
	struct vec4 c;
	vec4_from_rgba(&c, rgba);
	gs_effect_set_vec4(color_param, &c);
	gs_matrix_push();
	gs_matrix_translate3f(x, y, 0.0f);
	while (gs_effect_loop(solid, "Solid"))
		gs_draw_sprite(NULL, 0, (uint32_t)w, (uint32_t)h);
	gs_matrix_pop();
}

static float norm_to_meter_x(float val, float max_val, float width)
{
	float t = max_val > 0.0f ? (val / max_val) : 0.0f;
	if (t < 0.0f)
		t = 0.0f;
	if (t > 1.0f)
		t = 1.0f;
	return t * width;
}

static void draw_digit_3x5(gs_effect_t *solid, gs_eparam_t *color, float x, float y, int digit, float scale,
			   uint32_t rgba)
{
	static const uint8_t font[10][5] = {
		{7, 5, 5, 5, 7}, /* 0 */
		{2, 6, 2, 2, 7}, /* 1 */
		{7, 1, 7, 4, 7}, /* 2 */
		{7, 1, 7, 1, 7}, /* 3 */
		{5, 5, 7, 1, 1}, /* 4 */
		{7, 4, 7, 1, 7}, /* 5 */
		{7, 4, 7, 5, 7}, /* 6 */
		{7, 1, 1, 1, 1}, /* 7 */
		{7, 5, 7, 5, 7}, /* 8 */
		{7, 5, 7, 1, 7}, /* 9 */
	};
	if (digit < 0 || digit > 9)
		return;
	for (int row = 0; row < 5; row++) {
		for (int col = 0; col < 3; col++) {
			if (font[digit][row] & (1 << (2 - col)))
				draw_rect(solid, color, x + col * scale, y + row * scale, scale, scale, rgba);
		}
	}
}

static void draw_pivot_marker(gs_effect_t *solid, gs_eparam_t *color, float x, float y, int layer_num)
{
	/* Чорна обводка + червоний хрестик + білий центр */
	draw_rect(solid, color, x - 7.0f, y - 2.0f, 14.0f, 4.0f, 0xFF000000);
	draw_rect(solid, color, x - 2.0f, y - 7.0f, 4.0f, 14.0f, 0xFF000000);
	draw_rect(solid, color, x - 6.0f, y - 1.0f, 12.0f, 2.0f, 0xFF2020FF);
	draw_rect(solid, color, x - 1.0f, y - 6.0f, 2.0f, 12.0f, 0xFF2020FF);
	draw_rect(solid, color, x - 1.0f, y - 1.0f, 2.0f, 2.0f, 0xFFFFFFFF);

	/* Підпис номера шару поруч (1..15) */
	float lx = x + 7.0f, ly = y + 5.0f;
	float s = 2.0f;
	if (layer_num >= 10) {
		draw_rect(solid, color, lx - 2.0f, ly - 2.0f, 18.0f, 14.0f, 0xC0000000);
		draw_digit_3x5(solid, color, lx, ly, layer_num / 10, s, 0xFFFFFFFF);
		draw_digit_3x5(solid, color, lx + 8.0f, ly, layer_num % 10, s, 0xFFFFFFFF);
	} else {
		draw_rect(solid, color, lx - 2.0f, ly - 2.0f, 10.0f, 14.0f, 0xC0000000);
		draw_digit_3x5(solid, color, lx, ly, layer_num, s, 0xFFFFFFFF);
	}
}

static void render_debug(struct pngtuber *ctx, const struct vec2 *world_pivot, const bool *visible, const int *order,
			 int count)
{
	gs_effect_t *solid = obs_get_base_effect(OBS_EFFECT_SOLID);
	gs_eparam_t *color = solid ? gs_effect_get_param_by_name(solid, "color") : NULL;
	if (!solid || !color)
		return;

	/* результат у текстурі має бути premultiplied alpha */
	gs_blend_state_push();
	gs_blend_function_separate(GS_BLEND_SRCALPHA, GS_BLEND_INVSRCALPHA, GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);

	float w = (float)ctx->width - 20.0f;
	if (w >= 50.0f) {
		float x0 = 10.0f, h = 14.0f;

		/* Верхня шкала — блакитна (Sensitivity 0..1.0, як у PNGTuber-Plus) */
		float y_sens = 10.0f;
		draw_rect(solid, color, x0 - 2, y_sens - 2, w + 4, h + 4, 0xC0000000);
		float sw = norm_to_meter_x(ctx->volume_sensitivity, 1.0f, w);
		if (sw >= 1.0f)
			draw_rect(solid, color, x0, y_sens, sw, h, ctx->talking ? 0xFFFFC020 : 0xFF906020);
		draw_rect(solid, color, x0 + norm_to_meter_x(ctx->sense_limit, 1.0f, w) - 1, y_sens - 2, 2, h + 4,
			  0xFFFFFFFF);

		/* Нижня шкала — зелена (Volume 0..0.2, як у PNGTuber-Plus) */
		float y_vol = 30.0f;
		draw_rect(solid, color, x0 - 2, y_vol - 2, w + 4, h + 4, 0xC0000000);
		float vw = norm_to_meter_x(ctx->volume, VOLUME_MAX, w);
		if (vw >= 1.0f)
			draw_rect(solid, color, x0, y_vol, vw, h,
				  ctx->volume > ctx->volume_limit ? 0xFF30E040 : 0xFF207030);
		draw_rect(solid, color, x0 + norm_to_meter_x(ctx->volume_limit, VOLUME_MAX, w) - 1, y_vol - 2, 2, h + 4,
			  0xFF00E0FF);
	}

	/* Хрестики точок опори для видимих шарів (малюємо поверх спрайтів у порядку Z) */
	for (int k = 0; k < count; k++) {
		int idx = order[k];
		if (!visible[idx])
			continue;
		draw_pivot_marker(solid, color, world_pivot[idx].x, world_pivot[idx].y, idx + 1);
	}

	gs_blend_state_pop();
}

/* Малює всі шари в поточну ціль рендеру (координати полотна) */
static void draw_contents(struct pngtuber *ctx)
{
	/* Сортування за Z (стабільне: при рівних Z — за номером шару) */
	int order[MAX_LAYERS];
	int count = 0;
	for (int i = 0; i < MAX_LAYERS; i++)
		if (ctx->layer_visible[i])
			order[count++] = i;
	for (int a = 1; a < count; a++) {
		int v = order[a];
		int b = a - 1;
		while (b >= 0 && ctx->layers[order[b]].z > ctx->layers[v].z) {
			order[b + 1] = order[b];
			b--;
		}
		order[b + 1] = v;
	}

	gs_effect_t *effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	gs_eparam_t *image = effect ? gs_effect_get_param_by_name(effect, "image") : NULL;
	if (!effect || !image)
		return;

	const bool prev_srgb = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(true);
	gs_blend_state_push();
	gs_blend_function(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);

	for (int k = 0; k < count; k++) {
		int idx = order[k];
		const struct layer *l = &ctx->layers[idx];
		gs_texture_t *tex = pt_image_tex(&l->image);
		if (!tex)
			continue;

		gs_effect_set_texture_srgb(image, tex);
		gs_matrix_push();
		gs_matrix_mul(&ctx->world_draw_mat[idx]);
		while (gs_effect_loop(effect, "Draw"))
			gs_draw_sprite(tex, 0, pt_image_cx(&l->image), pt_image_cy(&l->image));
		gs_matrix_pop();
	}

	gs_blend_state_pop();
	gs_enable_framebuffer_srgb(prev_srgb);

	if (ctx->show_meter)
		render_debug(ctx, ctx->world_pivot, ctx->layer_visible, order, count);
}

static void pngtuber_render(void *data, gs_effect_t *unused)
{
	struct pngtuber *ctx = data;
	UNUSED_PARAMETER(unused);

	const uint32_t w = ctx->width, h = ctx->height;
	if (!w || !h)
		return;

	if (!ctx->texrender) {
		ctx->texrender = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
		if (!ctx->texrender)
			return;
	}

	/* 1) Малюємо аватар у текстуру розміром з полотно — так нічого
	 *    не вилазить за межі джерела (червону рамку в OBS). */
	gs_texrender_reset(ctx->texrender);
	if (!gs_texrender_begin_with_color_space(ctx->texrender, w, h, GS_CS_SRGB))
		return;

	struct vec4 clear;
	vec4_zero(&clear);
	gs_clear(GS_CLEAR_COLOR, &clear, 0.0f, 0);
	gs_ortho(0.0f, (float)w, 0.0f, (float)h, -100.0f, 100.0f);
	draw_contents(ctx);
	gs_texrender_end(ctx->texrender);

	/* 2) Виводимо текстуру в сцену */
	gs_texture_t *tex = gs_texrender_get_texture(ctx->texrender);
	if (!tex)
		return;

	gs_effect_t *effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	gs_eparam_t *image = effect ? gs_effect_get_param_by_name(effect, "image") : NULL;
	if (!effect || !image)
		return;

	const bool prev_srgb = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(true);
	gs_blend_state_push();
	gs_blend_function(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);

	gs_effect_set_texture_srgb(image, tex);
	while (gs_effect_loop(effect, "Draw"))
		gs_draw_sprite(tex, 0, w, h);

	gs_blend_state_pop();
	gs_enable_framebuffer_srgb(prev_srgb);
}

/* ------------------------------------------------------------------------- */
/* Властивості (вікно налаштувань)                                           */

struct enum_audio_ctx {
	obs_property_t *list;
	obs_source_t *self;
	const char *current;
	bool current_found;
};

static bool enum_audio_sources(void *param, obs_source_t *src)
{
	struct enum_audio_ctx *e = param;
	if (src == e->self)
		return true;
	if (!(obs_source_get_output_flags(src) & OBS_SOURCE_AUDIO))
		return true;
	const char *name = obs_source_get_name(src);
	if (!name || !*name)
		return true;
	obs_property_list_add_string(e->list, name, name);
	if (e->current && strcmp(e->current, name) == 0)
		e->current_found = true;
	return true;
}

static bool on_center_pivot_clicked(obs_properties_t *props, obs_property_t *property, void *data)
{
	UNUSED_PARAMETER(props);
	struct pngtuber *ctx = data;
	if (!ctx || !property)
		return false;

	const char *name = obs_property_name(property);
	if (!name || strncmp(name, "layer", 5) != 0)
		return false;

	int idx = atoi(name + 5) - 1;
	if (idx < 0 || idx >= MAX_LAYERS)
		return false;

	obs_enter_graphics();
	const struct layer *l = &ctx->layers[idx];
	uint32_t cx = l->image_loaded ? pt_image_cx(&l->image) : 0;
	uint32_t cy = l->image_loaded ? pt_image_cy(&l->image) : 0;
	obs_leave_graphics();

	if (cx == 0 || cy == 0)
		return false;

	char key_px[64], key_py[64];
	layer_key(key_px, sizeof(key_px), idx, "px");
	layer_key(key_py, sizeof(key_py), idx, "py");

	obs_data_t *settings = obs_source_get_settings(ctx->source);
	if (settings) {
		obs_data_set_int(settings, key_px, (long long)(cx / 2));
		obs_data_set_int(settings, key_py, (long long)(cy / 2));
		obs_source_update(ctx->source, settings);
		obs_data_release(settings);
	}
	return true;
}

static const char *path_basename(const char *path)
{
	if (!path || !*path)
		return "";
	const char *slash = strrchr(path, '/');
	const char *bslash = strrchr(path, '\\');
	const char *p = slash;
	if (!p || (bslash && bslash > p))
		p = bslash;
	return p ? (p + 1) : path;
}

static void format_layer_label(char *buf, size_t size, int idx, const char *path)
{
	const char *base = path_basename(path);
	if (base && *base)
		snprintf(buf, size, "%s %d (%s)", T("Layer"), idx + 1, base);
	else
		snprintf(buf, size, "%s %d", T("Layer"), idx + 1);
}

static void fill_parent_list(obs_property_t *p, int self_idx, const char *const paths[MAX_LAYERS])
{
	char label[320];
	obs_property_list_clear(p);
	obs_property_list_add_int(p, T("None"), 0);
	for (int j = 0; j < MAX_LAYERS; j++) {
		if (j == self_idx)
			continue;
		format_layer_label(label, sizeof(label), j, paths[j]);
		obs_property_list_add_int(p, label, j + 1);
	}
}

static void refresh_layer_labels(obs_properties_t *props, obs_data_t *settings)
{
	char key[64], label[320];
	const char *paths[MAX_LAYERS] = {0};

	for (int j = 0; j < MAX_LAYERS; j++) {
		layer_key(key, sizeof(key), j, "file");
		paths[j] = obs_data_get_string(settings, key);
	}

	for (int j = 0; j < MAX_LAYERS; j++) {
		layer_key(key, sizeof(key), j, NULL);
		obs_property_t *grp = obs_properties_get(props, key);
		if (grp) {
			format_layer_label(label, sizeof(label), j, paths[j]);
			obs_property_set_description(grp, label);
		}

		layer_key(key, sizeof(key), j, "parent");
		obs_property_t *plist = obs_properties_get(props, key);
		if (plist)
			fill_parent_list(plist, j, paths);

		layer_key(key, sizeof(key), j, "copy_to");
		obs_property_t *clist = obs_properties_get(props, key);
		if (clist)
			fill_parent_list(clist, j, paths);
	}
}

static bool on_layer_file_modified(obs_properties_t *props, obs_property_t *property, obs_data_t *settings)
{
	if (!props || !property || !settings)
		return false;

	const char *name = obs_property_name(property);
	if (!name || strncmp(name, "layer", 5) != 0)
		return false;

	int idx = atoi(name + 5) - 1;
	if (idx < 0 || idx >= MAX_LAYERS)
		return false;

	char key[64], label[320];
	layer_key(key, sizeof(key), idx, NULL);
	obs_property_t *grp = obs_properties_get(props, key);
	if (!grp)
		return false;

	const char *new_path = obs_data_get_string(settings, name);
	format_layer_label(label, sizeof(label), idx, new_path);

	const char *old_desc = obs_property_description(grp);
	if (old_desc && strcmp(old_desc, label) == 0)
		return false;

	refresh_layer_labels(props, settings);
	return true;
}

static bool on_copy_layer_clicked(obs_properties_t *props, obs_property_t *property, void *data)
{
	struct pngtuber *ctx = data;
	if (!ctx || !ctx->source || !property)
		return false;

	const char *name = obs_property_name(property);
	if (!name || strncmp(name, "layer", 5) != 0)
		return false;

	int src = atoi(name + 5) - 1;
	if (src < 0 || src >= MAX_LAYERS)
		return false;

	obs_data_t *settings = obs_source_get_settings(ctx->source);
	if (!settings)
		return false;

	char key_copy[64];
	layer_key(key_copy, sizeof(key_copy), src, "copy_to");
	int dst = (int)obs_data_get_int(settings, key_copy) - 1;
	if (dst < 0 || dst >= MAX_LAYERS || dst == src) {
		obs_data_release(settings);
		return false;
	}

	char sk[64], dk[64];

	/* Вмикаємо цільовий шар */
	layer_key(dk, sizeof(dk), dst, NULL);
	obs_data_set_bool(settings, dk, true);

	/* Файл копіюємо лише якщо у цільового шару ще не вибрана картинка */
	layer_key(sk, sizeof(sk), src, "file");
	layer_key(dk, sizeof(dk), dst, "file");
	const char *dst_file = obs_data_get_string(settings, dk);
	if (!dst_file || !*dst_file)
		obs_data_set_string(settings, dk, obs_data_get_string(settings, sk));

	/* Батько (не допускаємо прив'язки до самого себе) */
	layer_key(sk, sizeof(sk), src, "parent");
	layer_key(dk, sizeof(dk), dst, "parent");
	long long parent_val = obs_data_get_int(settings, sk);
	if (parent_val == dst + 1)
		parent_val = 0;
	obs_data_set_int(settings, dk, parent_val);

	static const char *const int_fields[] = {"x", "y", "px", "py", "z", "vis_talk", "vis_blink"};
	for (size_t f = 0; f < sizeof(int_fields) / sizeof(int_fields[0]); f++) {
		layer_key(sk, sizeof(sk), src, int_fields[f]);
		layer_key(dk, sizeof(dk), dst, int_fields[f]);
		obs_data_set_int(settings, dk, obs_data_get_int(settings, sk));
	}

	static const char *const dbl_fields[] = {
		"drag", "xfreq", "xamp", "yfreq", "yamp", "rdrag", "squash", "rmin", "rmax",
	};
	for (size_t f = 0; f < sizeof(dbl_fields) / sizeof(dbl_fields[0]); f++) {
		layer_key(sk, sizeof(sk), src, dbl_fields[f]);
		layer_key(dk, sizeof(dk), dst, dbl_fields[f]);
		obs_data_set_double(settings, dk, obs_data_get_double(settings, sk));
	}

	layer_key(sk, sizeof(sk), src, "ignore_bounce");
	layer_key(dk, sizeof(dk), dst, "ignore_bounce");
	obs_data_set_bool(settings, dk, obs_data_get_bool(settings, sk));

	obs_data_set_int(settings, key_copy, 0);
	obs_source_update(ctx->source, settings);
	if (props)
		refresh_layer_labels(props, settings);
	obs_data_release(settings);

	return true;
}

#define PTUB_MAGIC 0x42555450u /* "PTUB" (Little-Endian) */
#define PTUB_VERSION 1u
#define PTUB_MAX_JSON (16u * 1024u * 1024u)
#define PTUB_MAX_FILE (256ull * 1024ull * 1024ull)

static wchar_t *utf8_to_wide(const char *s)
{
	if (!s || !*s)
		return NULL;
	int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
	if (n <= 0)
		return NULL;
	wchar_t *w = bmalloc((size_t)n * sizeof(wchar_t));
	MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
	return w;
}

static char *wide_to_utf8(const wchar_t *w)
{
	if (!w || !*w)
		return NULL;
	int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
	if (n <= 0)
		return NULL;
	char *s = bmalloc((size_t)n);
	WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
	return s;
}

static void show_msg_utf8(const char *text, UINT flags)
{
	wchar_t *w = utf8_to_wide(text);
	wchar_t *title = utf8_to_wide(T("PNGTuberAvatar"));
	MessageBoxW(GetActiveWindow(), w ? w : L"Error", title ? title : L"PNGTuber", flags);
	bfree(w);
	bfree(title);
}

static void sanitize_name(const char *src, char *dst, size_t size, const char *fallback)
{
	const char *base = path_basename(src);
	size_t o = 0;
	if (base) {
		for (size_t i = 0; base[i] && o + 1 < size; i++) {
			unsigned char c = (unsigned char)base[i];
			if (c < 32 || strchr("\\/:*?\"<>|", (char)c))
				dst[o++] = '_';
			else
				dst[o++] = (char)c;
		}
	}
	dst[o] = '\0';
	if (o == 0 || strcmp(dst, ".") == 0 || strcmp(dst, "..") == 0)
		snprintf(dst, size, "%s", fallback);
}

static uint8_t *read_file_utf8(const char *path, size_t *out_size)
{
	*out_size = 0;
	wchar_t *wp = utf8_to_wide(path);
	if (!wp)
		return NULL;
	FILE *f = _wfopen(wp, L"rb");
	bfree(wp);
	if (!f)
		return NULL;

	if (_fseeki64(f, 0, SEEK_END) != 0) {
		fclose(f);
		return NULL;
	}
	__int64 len = _ftelli64(f);
	if (len < 0 || (uint64_t)len > PTUB_MAX_FILE || _fseeki64(f, 0, SEEK_SET) != 0) {
		fclose(f);
		return NULL;
	}

	size_t sz = (size_t)len;
	uint8_t *buf = sz > 0 ? bmalloc(sz) : bmalloc(1);
	if (sz > 0 && fread(buf, 1, sz, f) != sz) {
		bfree(buf);
		fclose(f);
		return NULL;
	}
	fclose(f);
	*out_size = sz;
	return buf;
}

static bool write_file_utf8(const char *path, const void *data, size_t size)
{
	wchar_t *wp = utf8_to_wide(path);
	if (!wp)
		return false;
	FILE *f = _wfopen(wp, L"wb");
	bfree(wp);
	if (!f)
		return false;
	bool ok = (size == 0) || (fwrite(data, 1, size, f) == size);
	fclose(f);
	return ok;
}

static bool on_export_clicked(obs_properties_t *props, obs_property_t *property, void *data)
{
	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(property);
	struct pngtuber *ctx = data;
	if (!ctx || !ctx->source)
		return false;

	wchar_t path_w[1024] = {0};
	char clean_src_name[128];
	sanitize_name(obs_source_get_name(ctx->source), clean_src_name, sizeof(clean_src_name), "avatar");
	wchar_t *wname = utf8_to_wide(clean_src_name);
	if (wname) {
		wcsncpy_s(path_w, 1024, wname, _TRUNCATE);
		bfree(wname);
	}

	OPENFILENAMEW ofn = {0};
	ofn.lStructSize = sizeof(ofn);
	ofn.hwndOwner = GetActiveWindow();
	ofn.lpstrFilter = L"PNGTuber Package (*.pngtube)\0*.pngtube\0All Files (*.*)\0*.*\0";
	ofn.lpstrFile = path_w;
	ofn.nMaxFile = 1024;
	ofn.lpstrDefExt = L"pngtube";
	ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
	if (!GetSaveFileNameW(&ofn))
		return false;

	obs_data_t *settings = obs_source_get_settings(ctx->source);
	if (!settings)
		return false;

	obs_data_t *clean = obs_data_create();
	obs_data_apply(clean, settings);
	obs_data_erase(clean, "mic_source");
	obs_data_erase(clean, "author_info");

	struct {
		int32_t idx;
		char name[260];
		uint8_t *data;
		size_t size;
	} files[MAX_LAYERS] = {0};
	uint32_t file_count = 0;

	char key[64];
	for (int i = 0; i < MAX_LAYERS; i++) {
		layer_key(key, sizeof(key), i, "file");
		const char *fpath = obs_data_get_string(settings, key);
		obs_data_erase(clean, key);
		if (!fpath || !*fpath)
			continue;

		size_t fsz = 0;
		uint8_t *fbuf = read_file_utf8(fpath, &fsz);
		if (!fbuf)
			continue;

		files[file_count].idx = i;
		sanitize_name(fpath, files[file_count].name, sizeof(files[file_count].name), "sprite.png");
		files[file_count].data = fbuf;
		files[file_count].size = fsz;
		file_count++;
	}

	const char *json = obs_data_get_json(clean);
	if (!json)
		json = "{}";
	uint32_t json_len = (uint32_t)strlen(json);

	FILE *out = _wfopen(path_w, L"wb");
	bool ok = out != NULL;
	if (ok) {
		uint32_t magic = PTUB_MAGIC;
		uint32_t ver = PTUB_VERSION;
		ok = fwrite(&magic, 4, 1, out) == 1 && fwrite(&ver, 4, 1, out) == 1 &&
		     fwrite(&json_len, 4, 1, out) == 1 &&
		     (json_len == 0 || fwrite(json, 1, json_len, out) == json_len) &&
		     fwrite(&file_count, 4, 1, out) == 1;

		for (uint32_t i = 0; ok && i < file_count; i++) {
			uint32_t nlen = (uint32_t)strlen(files[i].name);
			uint64_t dlen = (uint64_t)files[i].size;
			ok = fwrite(&files[i].idx, 4, 1, out) == 1 && fwrite(&nlen, 4, 1, out) == 1 &&
			     fwrite(files[i].name, 1, nlen, out) == nlen && fwrite(&dlen, 8, 1, out) == 1 &&
			     (dlen == 0 || fwrite(files[i].data, 1, files[i].size, out) == files[i].size);
		}
		if (fclose(out) != 0)
			ok = false;
	}

	for (uint32_t i = 0; i < file_count; i++)
		bfree(files[i].data);
	obs_data_release(clean);
	obs_data_release(settings);

	if (ok)
		show_msg_utf8(T("Export.Success"), MB_OK | MB_ICONINFORMATION);
	else
		show_msg_utf8(T("Export.Error"), MB_OK | MB_ICONERROR);
	return false;
}

static bool on_import_clicked(obs_properties_t *props, obs_property_t *property, void *data)
{
	UNUSED_PARAMETER(property);
	struct pngtuber *ctx = data;
	if (!ctx || !ctx->source)
		return false;

	wchar_t path_w[1024] = {0};
	OPENFILENAMEW ofn = {0};
	ofn.lStructSize = sizeof(ofn);
	ofn.hwndOwner = GetActiveWindow();
	ofn.lpstrFilter = L"PNGTuber Package (*.pngtube)\0*.pngtube\0All Files (*.*)\0*.*\0";
	ofn.lpstrFile = path_w;
	ofn.nMaxFile = 1024;
	ofn.Flags = OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
	if (!GetOpenFileNameW(&ofn))
		return false;

	FILE *in = _wfopen(path_w, L"rb");
	if (!in) {
		show_msg_utf8(T("Import.Error"), MB_OK | MB_ICONERROR);
		return false;
	}

	__int64 total_len = -1;
	if (_fseeki64(in, 0, SEEK_END) == 0) {
		total_len = _ftelli64(in);
		if (_fseeki64(in, 0, SEEK_SET) != 0)
			total_len = -1;
	}

	uint32_t magic = 0, ver = 0, json_len = 0, file_count = 0;
	if (total_len < 16 || fread(&magic, 4, 1, in) != 1 || fread(&ver, 4, 1, in) != 1 || magic != PTUB_MAGIC ||
	    ver != PTUB_VERSION || fread(&json_len, 4, 1, in) != 1 || json_len > PTUB_MAX_JSON ||
	    (uint64_t)json_len > (uint64_t)(total_len - 12)) {
		fclose(in);
		show_msg_utf8(T("Import.Error"), MB_OK | MB_ICONERROR);
		return false;
	}

	char *json_buf = bmalloc((size_t)json_len + 1);
	if (json_len > 0 && fread(json_buf, 1, json_len, in) != json_len) {
		bfree(json_buf);
		fclose(in);
		show_msg_utf8(T("Import.Error"), MB_OK | MB_ICONERROR);
		return false;
	}
	json_buf[json_len] = '\0';

	obs_data_t *imp = obs_data_create_from_json(json_buf);
	bfree(json_buf);
	if (!imp || fread(&file_count, 4, 1, in) != 1 || file_count > MAX_LAYERS) {
		if (imp)
			obs_data_release(imp);
		fclose(in);
		show_msg_utf8(T("Import.Error"), MB_OK | MB_ICONERROR);
		return false;
	}

	/* Готуємо папку для спрайтів: <obs_config>/plugin_config/obs-pngtuber/avatars/<pkg>_<tick> */
	char *pkg_utf8 = wide_to_utf8(path_w);
	char pkg_clean[96];
	sanitize_name(pkg_utf8, pkg_clean, sizeof(pkg_clean), "avatar");
	bfree(pkg_utf8);
	char *dot = strrchr(pkg_clean, '.');
	if (dot && dot != pkg_clean)
		*dot = '\0';

	char *avatars_root = obs_module_config_path("avatars");
	if (!avatars_root) {
		obs_data_release(imp);
		fclose(in);
		show_msg_utf8(T("Import.Error"), MB_OK | MB_ICONERROR);
		return false;
	}

	struct dstr dir = {0};
	dstr_printf(&dir, "%s/%s_%08llx", avatars_root, pkg_clean, (unsigned long long)GetTickCount64());
	bfree(avatars_root);
	dstr_replace(&dir, "\\", "/");
	if (os_mkdirs(dir.array) == MKDIR_ERROR) {
		dstr_free(&dir);
		obs_data_release(imp);
		fclose(in);
		show_msg_utf8(T("Import.Error"), MB_OK | MB_ICONERROR);
		return false;
	}

	bool ok = true;
	char used_names[MAX_LAYERS][260] = {0};
	uint32_t used_n = 0;

	for (uint32_t i = 0; ok && i < file_count; i++) {
		int32_t layer_idx = -1;
		uint32_t nlen = 0;
		uint64_t dlen = 0;
		if (fread(&layer_idx, 4, 1, in) != 1 || fread(&nlen, 4, 1, in) != 1 || layer_idx < 0 ||
		    layer_idx >= MAX_LAYERS || nlen == 0 || nlen > 512) {
			ok = false;
			break;
		}

		char raw_name[513];
		if (fread(raw_name, 1, nlen, in) != nlen || fread(&dlen, 8, 1, in) != 1 || dlen > PTUB_MAX_FILE) {
			ok = false;
			break;
		}
		__int64 cur_pos = _ftelli64(in);
		if (cur_pos < 0 || cur_pos > total_len || dlen > (uint64_t)(total_len - cur_pos)) {
			ok = false;
			break;
		}
		raw_name[nlen] = '\0';

		char safe_name[260];
		sanitize_name(raw_name, safe_name, sizeof(safe_name), "sprite.png");

		size_t sz = (size_t)dlen;
		uint8_t *fbuf = sz > 0 ? bmalloc(sz) : bmalloc(1);
		if (sz > 0 && fread(fbuf, 1, sz, in) != sz) {
			bfree(fbuf);
			ok = false;
			break;
		}

		bool collision = false;
		for (uint32_t u = 0; u < used_n; u++) {
			if (strcmp(used_names[u], safe_name) == 0) {
				collision = true;
				break;
			}
		}

		struct dstr dst_path = {0};
		if (collision) {
			struct dstr sub = {0};
			dstr_printf(&sub, "%s/L%d", dir.array, layer_idx + 1);
			os_mkdirs(sub.array);
			dstr_printf(&dst_path, "%s/%s", sub.array, safe_name);
			dstr_free(&sub);
		} else {
			snprintf(used_names[used_n++], sizeof(used_names[0]), "%s", safe_name);
			dstr_printf(&dst_path, "%s/%s", dir.array, safe_name);
		}

		if (write_file_utf8(dst_path.array, fbuf, sz)) {
			char key[64];
			layer_key(key, sizeof(key), layer_idx, "file");
			obs_data_set_string(imp, key, dst_path.array);
		} else {
			ok = false;
		}

		dstr_free(&dst_path);
		bfree(fbuf);
	}
	fclose(in);
	dstr_free(&dir);

	if (!ok) {
		obs_data_release(imp);
		show_msg_utf8(T("Import.Error"), MB_OK | MB_ICONERROR);
		return false;
	}

	obs_data_t *settings = obs_source_get_settings(ctx->source);
	if (settings) {
		char *saved_mic = bstrdup(obs_data_get_string(settings, "mic_source"));
		obs_data_clear(settings);
		obs_data_apply(settings, imp);
		if (saved_mic && *saved_mic)
			obs_data_set_string(settings, "mic_source", saved_mic);
		bfree(saved_mic);

		obs_source_update(ctx->source, settings);
		if (props)
			refresh_layer_labels(props, settings);
		obs_data_release(settings);
	}
	obs_data_release(imp);

	return true;
}

static obs_properties_t *pngtuber_properties(void *data)
{
	struct pngtuber *ctx = data;
	obs_properties_t *props = obs_properties_create();
	obs_property_t *p;
	char key[64];
	char label[320];

	/* --- Імпорт / Експорт --- */
	obs_properties_add_button2(props, "import_avatar", T("ImportAvatar"), on_import_clicked, NULL);
	obs_properties_add_button2(props, "export_avatar", T("ExportAvatar"), on_export_clicked, NULL);
	obs_properties_add_text(props, "author_info", T("AuthorLabel"), OBS_TEXT_INFO);

	/* --- Аудіо --- */
	p = obs_properties_add_list(props, "mic_source", T("MicSource"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(p, T("None"), "");
	struct enum_audio_ctx e = {p, ctx ? ctx->source : NULL, NULL, false};
	if (ctx) {
		AcquireSRWLockShared(&ctx->bind_lock);
		char *cur = ctx->mic_name ? bstrdup(ctx->mic_name) : NULL;
		ReleaseSRWLockShared(&ctx->bind_lock);
		e.current = cur;
		obs_enum_sources(enum_audio_sources, &e);
		/* збережене джерело ще не існує — не губимо його */
		if (cur && *cur && !e.current_found)
			obs_property_list_add_string(p, cur, cur);
		bfree(cur);
	} else {
		obs_enum_sources(enum_audio_sources, &e);
	}

	p = obs_properties_add_float_slider(props, "volume_limit", T("VolumeLimit"), 0.0, VOLUME_MAX, 0.001);
	obs_property_set_long_description(p, T("VolumeLimit.Description"));

	p = obs_properties_add_float_slider(props, "sense_limit", T("SenseLimit"), 0.0, 1.0, 0.01);
	obs_property_set_long_description(p, T("SenseLimit.Description"));

	obs_properties_add_bool(props, "show_meter", T("ShowMeter"));

	p = obs_properties_add_int_slider(props, "blink_chance", T("BlinkChance"), 1, 300, 1);
	obs_property_set_long_description(p, T("BlinkChance.Description"));

	p = obs_properties_add_int_slider(props, "blink_speed", T("BlinkSpeed"), 0, 20, 1);
	obs_property_set_long_description(p, T("BlinkSpeed.Description"));

	p = obs_properties_add_int_slider(props, "bounce", T("Bounce"), 0, 500, 10);
	obs_property_set_long_description(p, T("Bounce.Description"));

	p = obs_properties_add_int_slider(props, "gravity", T("Gravity"), 0, 3000, 50);
	obs_property_set_long_description(p, T("Gravity.Description"));

	/* --- Полотно --- */
	p = obs_properties_add_int(props, "width", T("Width"), 16, 8192, 1);
	obs_property_int_set_suffix(p, " px");
	p = obs_properties_add_int(props, "height", T("Height"), 16, 8192, 1);
	obs_property_int_set_suffix(p, " px");

	/* --- Шари --- */
	obs_data_t *cur_settings = (ctx && ctx->source) ? obs_source_get_settings(ctx->source) : NULL;
	const char *paths[MAX_LAYERS] = {0};
	if (cur_settings) {
		for (int i = 0; i < MAX_LAYERS; i++) {
			layer_key(key, sizeof(key), i, "file");
			paths[i] = obs_data_get_string(cur_settings, key);
		}
	}

	struct dstr filter = {0};
	dstr_copy(&filter, T("ImageFiles"));
	dstr_cat(&filter, " (*.png *.jpg *.jpeg *.gif *.bmp *.tga *.webp);;");
	dstr_cat(&filter, T("AllFiles"));
	dstr_cat(&filter, " (*.*)");

	for (int i = 0; i < MAX_LAYERS; i++) {
		obs_properties_t *g = obs_properties_create();

		layer_key(key, sizeof(key), i, "file");
		p = obs_properties_add_path(g, key, T("Layer.File"), OBS_PATH_FILE, filter.array, NULL);
		obs_property_set_modified_callback(p, on_layer_file_modified);

		layer_key(key, sizeof(key), i, "parent");
		p = obs_properties_add_list(g, key, T("Layer.Parent"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
		fill_parent_list(p, i, paths);

		layer_key(key, sizeof(key), i, "x");
		p = obs_properties_add_int(g, key, T("Layer.X"), -8192, 8192, 1);
		obs_property_int_set_suffix(p, " px");
		layer_key(key, sizeof(key), i, "y");
		p = obs_properties_add_int(g, key, T("Layer.Y"), -8192, 8192, 1);
		obs_property_int_set_suffix(p, " px");
		layer_key(key, sizeof(key), i, "px");
		p = obs_properties_add_int(g, key, T("Layer.PivotX"), -8192, 8192, 1);
		obs_property_int_set_suffix(p, " px");
		layer_key(key, sizeof(key), i, "py");
		p = obs_properties_add_int(g, key, T("Layer.PivotY"), -8192, 8192, 1);
		obs_property_int_set_suffix(p, " px");
		layer_key(key, sizeof(key), i, "center_pivot");
		obs_properties_add_button2(g, key, T("Layer.CenterPivot"), on_center_pivot_clicked, NULL);
		layer_key(key, sizeof(key), i, "z");
		obs_properties_add_int(g, key, T("Layer.Z"), -100, 100, 1);

		layer_key(key, sizeof(key), i, "vis_talk");
		p = obs_properties_add_list(g, key, T("Layer.VisTalk"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
		obs_property_list_add_int(p, T("VisTalk.Always"), VIS_TALK_ALWAYS);
		obs_property_list_add_int(p, T("VisTalk.Talking"), VIS_TALK_SPEAKING);
		obs_property_list_add_int(p, T("VisTalk.Silent"), VIS_TALK_SILENT);
		obs_property_list_add_int(p, T("VisTalk.Hidden"), VIS_TALK_HIDDEN);

		layer_key(key, sizeof(key), i, "vis_blink");
		p = obs_properties_add_list(g, key, T("Layer.VisBlink"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
		obs_property_list_add_int(p, T("VisBlink.Always"), VIS_BLINK_ALWAYS);
		obs_property_list_add_int(p, T("VisBlink.Open"), VIS_BLINK_OPEN);
		obs_property_list_add_int(p, T("VisBlink.Closed"), VIS_BLINK_CLOSED);

		layer_key(key, sizeof(key), i, "drag");
		obs_properties_add_float_slider(g, key, T("Layer.Drag"), 0.0, 30.0, 0.5);
		layer_key(key, sizeof(key), i, "ignore_bounce");
		obs_properties_add_bool(g, key, T("Layer.IgnoreBounce"));

		layer_key(key, sizeof(key), i, "xfreq");
		p = obs_properties_add_float_slider(g, key, T("Layer.XFreq"), 0.0, 5.0, 0.01);
		obs_property_float_set_suffix(p, " Hz");
		layer_key(key, sizeof(key), i, "xamp");
		p = obs_properties_add_float_slider(g, key, T("Layer.XAmp"), 0.0, 100.0, 0.5);
		obs_property_float_set_suffix(p, " px");
		layer_key(key, sizeof(key), i, "yfreq");
		p = obs_properties_add_float_slider(g, key, T("Layer.YFreq"), 0.0, 5.0, 0.01);
		obs_property_float_set_suffix(p, " Hz");
		layer_key(key, sizeof(key), i, "yamp");
		p = obs_properties_add_float_slider(g, key, T("Layer.YAmp"), 0.0, 100.0, 0.5);
		obs_property_float_set_suffix(p, " px");

		layer_key(key, sizeof(key), i, "rdrag");
		obs_properties_add_float_slider(g, key, T("Layer.RotDrag"), -100.0, 100.0, 0.5);
		layer_key(key, sizeof(key), i, "squash");
		obs_properties_add_float_slider(g, key, T("Layer.Squash"), -30.0, 30.0, 0.25);
		layer_key(key, sizeof(key), i, "rmin");
		p = obs_properties_add_float_slider(g, key, T("Layer.RotMin"), -180.0, 0.0, 1.0);
		obs_property_float_set_suffix(p, " °");
		layer_key(key, sizeof(key), i, "rmax");
		p = obs_properties_add_float_slider(g, key, T("Layer.RotMax"), 0.0, 180.0, 1.0);
		obs_property_float_set_suffix(p, " °");

		layer_key(key, sizeof(key), i, "copy_to");
		p = obs_properties_add_list(g, key, T("Layer.CopyTo"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
		fill_parent_list(p, i, paths);

		layer_key(key, sizeof(key), i, "copy_btn");
		obs_properties_add_button2(g, key, T("Layer.CopyBtn"), on_copy_layer_clicked, NULL);

		layer_key(key, sizeof(key), i, NULL);
		format_layer_label(label, sizeof(label), i, paths[i]);
		obs_properties_add_group(props, key, label, OBS_GROUP_CHECKABLE, g);
	}

	if (cur_settings)
		obs_data_release(cur_settings);
	dstr_free(&filter);
	return props;
}

static void pngtuber_defaults(obs_data_t *settings)
{
	char key[64];

	obs_data_set_default_string(
		settings, "author_info",
		"<a href=\"" PNGTUBER_URL "\">" PNGTUBER_URL "</a> &nbsp;(v" PNGTUBER_VERSION ")");
	obs_data_set_default_string(settings, "mic_source", "");
	obs_data_set_default_double(settings, "volume_limit", 0.015);
	obs_data_set_default_double(settings, "sense_limit", 0.75);
	obs_data_set_default_bool(settings, "show_meter", false);
	obs_data_set_default_int(settings, "blink_chance", 200);
	obs_data_set_default_int(settings, "blink_speed", 1);
	obs_data_set_default_int(settings, "bounce", 250);
	obs_data_set_default_int(settings, "gravity", 1000);
	obs_data_set_default_int(settings, "width", 800);
	obs_data_set_default_int(settings, "height", 800);

	for (int i = 0; i < MAX_LAYERS; i++) {
		layer_key(key, sizeof(key), i, NULL);
		obs_data_set_default_bool(settings, key, i == 0);
		layer_key(key, sizeof(key), i, "parent");
		obs_data_set_default_int(settings, key, 0);
		layer_key(key, sizeof(key), i, "z");
		obs_data_set_default_int(settings, key, i);
		layer_key(key, sizeof(key), i, "vis_talk");
		obs_data_set_default_int(settings, key, VIS_TALK_ALWAYS);
		layer_key(key, sizeof(key), i, "vis_blink");
		obs_data_set_default_int(settings, key, VIS_BLINK_ALWAYS);
		layer_key(key, sizeof(key), i, "rmin");
		obs_data_set_default_double(settings, key, -180.0);
		layer_key(key, sizeof(key), i, "rmax");
		obs_data_set_default_double(settings, key, 180.0);
	}
}

static enum gs_color_space pngtuber_color_space(void *data, size_t count, const enum gs_color_space *preferred_spaces)
{
	UNUSED_PARAMETER(data);
	UNUSED_PARAMETER(count);
	UNUSED_PARAMETER(preferred_spaces);
	return GS_CS_SRGB;
}

struct obs_source_info pngtuber_source_info = {
	.id = "pngtuber_avatar_source",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_SRGB,
	.get_name = pngtuber_get_name,
	.create = pngtuber_create,
	.destroy = pngtuber_destroy,
	.update = pngtuber_update,
	.get_defaults = pngtuber_defaults,
	.get_properties = pngtuber_properties,
	.get_width = pngtuber_get_width,
	.get_height = pngtuber_get_height,
	.video_tick = pngtuber_tick,
	.video_render = pngtuber_render,
	.video_get_color_space = pngtuber_color_space,
	.icon_type = OBS_ICON_TYPE_IMAGE,
};
