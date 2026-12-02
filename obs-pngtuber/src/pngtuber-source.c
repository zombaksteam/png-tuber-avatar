/*
 * obs-pngtuber — простий PNGTuber-аватар як джерело OBS.
 *
 * Джерело малює до MAX_LAYERS шарів-спрайтів, які показуються/ховаються
 * залежно від того, чи говорить користувач (рівень звуку з вибраного
 * аудіоджерела OBS), та плавно "плавають" за синусоїдою по X і Y.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <obs-module.h>
#include <graphics/image-file.h>
#include <util/dstr.h>
#include <util/platform.h>

#include <math.h>
#include <string.h>
#include <stdio.h>

#define MAX_LAYERS 15
#define METER_MIN_DB -60.0f
#define LEVEL_DECAY_DB_PER_SEC 40.0f
#define REBIND_INTERVAL_SEC 1.0f
#define BLINK_TICK_SEC (1.0f / 60.0f)
#define BLINK_DURATION_TICKS 12
#define BLINK_COOLDOWN_BASE_TICKS 420.0f

#define T(s) obs_module_text(s)
#define LOG(level, fmt, ...) blog(level, "[pngtuber] " fmt, ##__VA_ARGS__)

#define TWO_PI 6.283185307179586
#define DEG_TO_RAD 0.017453292519943295f

enum layer_visibility {
	VIS_HIDDEN = 0,
	VIS_ALWAYS = 1,
	VIS_TALKING = 2,
	VIS_SILENT = 3,
	VIS_TALKING_BLINK = 4,
	VIS_SILENT_BLINK = 5,
};

struct layer {
	bool enabled;
	char *path;
	gs_image_file4_t image;
	bool image_loaded;

	int parent; /* -1 = немає, інакше індекс 0..MAX_LAYERS-1 */
	float x, y;
	float pivot_x, pivot_y;
	int z;
	int visibility;

	float x_freq, x_amp;
	float y_freq, y_amp;
	float rot;
	float rot_freq, rot_amp;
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
	float peak_since_tick; /* лінійний пік з аудіопотоку, 0..1+ */

	float low_db, high_db;
	float hold_sec;

	int blink_chance; /* 1..300: шанс 1 з N за тік (60 Гц) */
	int blink_speed;  /* 0..20: як у PNGTuber-Plus */

	/* Стан (тільки графічний/tick потік) */
	float level_db;
	bool talking;
	float hold_left;
	double time;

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

static void audio_capture_cb(void *param, obs_source_t *source, const struct audio_data *audio, bool muted)
{
	struct pngtuber *ctx = param;
	UNUSED_PARAMETER(source);

	float peak = 0.0f;
	if (!muted && audio) {
		size_t channels = audio_output_get_channels(obs_get_audio());
		for (size_t c = 0; c < channels && c < MAX_AV_PLANES; c++) {
			const float *samples = (const float *)audio->data[c];
			if (!samples)
				continue;
			for (uint32_t i = 0; i < audio->frames; i++) {
				float v = fabsf(samples[i]);
				if (v > peak)
					peak = v;
			}
		}
	}

	AcquireSRWLockExclusive(&ctx->peak_lock);
	if (peak > ctx->peak_since_tick)
		ctx->peak_since_tick = peak;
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
		gs_image_file4_free(&l->image);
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
	gs_image_file4_t img;
	memset(&img, 0, sizeof(img));
	bool ok = false;
	if (*path) {
		gs_image_file4_init(&img, path, GS_IMAGE_ALPHA_PREMULTIPLY_SRGB);
		ok = img.image3.image2.image.loaded;
		if (!ok)
			LOG(LOG_WARNING, "не вдалося завантажити '%s'", path);
	}

	obs_enter_graphics();
	layer_free_image(l);
	if (ok) {
		gs_image_file4_init_texture(&img);
		l->image = img;
		l->image_loaded = true;
	} else if (*path) {
		gs_image_file4_free(&img);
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
	ctx->width = (uint32_t)obs_data_get_int(settings, "width");
	ctx->height = (uint32_t)obs_data_get_int(settings, "height");
	ctx->show_meter = obs_data_get_bool(settings, "show_meter");

	for (int i = 0; i < MAX_LAYERS; i++) {
		struct layer *l = &ctx->layers[i];

		layer_key(key, sizeof(key), i, NULL);
		l->enabled = obs_data_get_bool(settings, key);

		layer_key(key, sizeof(key), i, "parent");
		l->parent = (int)obs_data_get_int(settings, key) - 1;
		if (l->parent < -1 || l->parent >= MAX_LAYERS || l->parent == i)
			l->parent = -1;

		layer_key(key, sizeof(key), i, "x");
		l->x = (float)obs_data_get_int(settings, key);
		layer_key(key, sizeof(key), i, "y");
		l->y = (float)obs_data_get_int(settings, key);
		layer_key(key, sizeof(key), i, "px");
		l->pivot_x = (float)obs_data_get_int(settings, key);
		layer_key(key, sizeof(key), i, "py");
		l->pivot_y = (float)obs_data_get_int(settings, key);
		layer_key(key, sizeof(key), i, "z");
		l->z = (int)obs_data_get_int(settings, key);
		layer_key(key, sizeof(key), i, "vis");
		l->visibility = (int)obs_data_get_int(settings, key);

		layer_key(key, sizeof(key), i, "xfreq");
		l->x_freq = (float)obs_data_get_double(settings, key);
		layer_key(key, sizeof(key), i, "xamp");
		l->x_amp = (float)obs_data_get_double(settings, key);
		layer_key(key, sizeof(key), i, "yfreq");
		l->y_freq = (float)obs_data_get_double(settings, key);
		layer_key(key, sizeof(key), i, "yamp");
		l->y_amp = (float)obs_data_get_double(settings, key);
		layer_key(key, sizeof(key), i, "rot");
		l->rot = (float)obs_data_get_double(settings, key);
		layer_key(key, sizeof(key), i, "rfreq");
		l->rot_freq = (float)obs_data_get_double(settings, key);
		layer_key(key, sizeof(key), i, "ramp");
		l->rot_amp = (float)obs_data_get_double(settings, key);
	}

	float lo = (float)obs_data_get_double(settings, "threshold_low");
	float hi = (float)obs_data_get_double(settings, "threshold_high");
	if (lo > hi) {
		float t = lo;
		lo = hi;
		hi = t;
	}
	ctx->low_db = lo;
	ctx->high_db = hi;
	ctx->hold_sec = (float)obs_data_get_int(settings, "hold_ms") / 1000.0f;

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
	obs_leave_graphics();

	set_mic_name(ctx, obs_data_get_string(settings, "mic_source"));
}

static void *pngtuber_create(obs_data_t *settings, obs_source_t *source)
{
	struct pngtuber *ctx = bzalloc(sizeof(struct pngtuber));
	ctx->source = source;
	InitializeSRWLock(&ctx->bind_lock);
	InitializeSRWLock(&ctx->peak_lock);
	ctx->level_db = -100.0f;
	ctx->rng_state = (uint32_t)(GetTickCount64() ^ (uintptr_t)ctx);
	if (ctx->rng_state == 0)
		ctx->rng_state = 0x12345678u;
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

static void pngtuber_tick(void *data, float seconds)
{
	struct pngtuber *ctx = data;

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
	float peak = ctx->peak_since_tick;
	ctx->peak_since_tick = 0.0f;
	ReleaseSRWLockExclusive(&ctx->peak_lock);

	float peak_db = peak > 0.00001f ? 20.0f * log10f(peak) : -100.0f;

	/* Рівень як у звичайного індикатора: миттєво вгору, плавно вниз */
	float decayed = ctx->level_db - LEVEL_DECAY_DB_PER_SEC * seconds;
	ctx->level_db = peak_db > decayed ? peak_db : decayed;
	if (ctx->level_db < -100.0f)
		ctx->level_db = -100.0f;

	/* Гістерезис: почали говорити — коли рівень >= верхнього порогу,
	 * перестали — коли рівень < нижнього порогу довше за hold. */
	if (ctx->level_db >= ctx->high_db) {
		ctx->talking = true;
		ctx->hold_left = ctx->hold_sec;
	} else if (ctx->talking) {
		if (ctx->level_db >= ctx->low_db) {
			ctx->hold_left = ctx->hold_sec;
		} else {
			ctx->hold_left -= seconds;
			if (ctx->hold_left <= 0.0f)
				ctx->talking = false;
		}
	}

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

		if ((float)ctx->blink_tick > cooldown_ticks) {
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
}

static bool layer_visible_self(const struct pngtuber *ctx, const struct layer *l)
{
	if (!l->enabled || !l->image_loaded)
		return false;
	switch (l->visibility) {
	case VIS_ALWAYS:
		return true;
	case VIS_TALKING:
		return ctx->talking && !ctx->blinking;
	case VIS_SILENT:
		return !ctx->talking && !ctx->blinking;
	case VIS_TALKING_BLINK:
		return ctx->talking && ctx->blinking;
	case VIS_SILENT_BLINK:
		return !ctx->talking && ctx->blinking;
	default:
		return false;
	}
}

/* Обчислює світову точку опори, кут повороту (рад) та видимість шару.
 * Дочірній шар: позиція і поворот задаються відносно батька, рухається
 * й обертається разом з ним та ховається, якщо прихований батько. */
static void resolve_layers(const struct pngtuber *ctx, struct vec2 *world_pivot, float *world_angle, bool *visible)
{
	struct vec2 world_origin[MAX_LAYERS];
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
			const struct layer *l = &ctx->layers[idx];

			float ox = 0.0f, oy = 0.0f;
			if (l->x_amp != 0.0f && l->x_freq != 0.0f)
				ox = l->x_amp * (float)sin(TWO_PI * l->x_freq * ctx->time);
			if (l->y_amp != 0.0f && l->y_freq != 0.0f)
				oy = l->y_amp * (float)sin(TWO_PI * l->y_freq * ctx->time);

			float rot_deg = l->rot;
			if (l->rot_amp != 0.0f && l->rot_freq != 0.0f)
				rot_deg += l->rot_amp * (float)sin(TWO_PI * l->rot_freq * ctx->time);
			float local_angle = rot_deg * DEG_TO_RAD;

			float p_ox = 0.0f, p_oy = 0.0f, p_ang = 0.0f;
			bool pvis = true;
			int p = l->parent;
			if (p >= 0 && !(cyclic && k == n - 1) && done[p]) {
				p_ox = world_origin[p].x;
				p_oy = world_origin[p].y;
				p_ang = world_angle[p];
				pvis = visible[p];
			}

			/* Позиція точки опори в координатах батька */
			float lx = l->x + ox + l->pivot_x;
			float ly = l->y + oy + l->pivot_y;
			float cp = cosf(p_ang), sp = sinf(p_ang);
			world_pivot[idx].x = p_ox + lx * cp - ly * sp;
			world_pivot[idx].y = p_oy + lx * sp + ly * cp;

			float wang = p_ang + local_angle;
			world_angle[idx] = wang;

			/* Повернений верхній-лівий кут шару для його дочірніх елементів */
			float cw = cosf(wang), sw = sinf(wang);
			world_origin[idx].x = world_pivot[idx].x - (l->pivot_x * cw - l->pivot_y * sw);
			world_origin[idx].y = world_pivot[idx].y - (l->pivot_x * sw + l->pivot_y * cw);

			visible[idx] = pvis && layer_visible_self(ctx, l);
			done[idx] = true;
		}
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

static float db_to_meter_x(float db, float width)
{
	float t = (db - METER_MIN_DB) / (0.0f - METER_MIN_DB);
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
	gs_eparam_t *color = gs_effect_get_param_by_name(solid, "color");

	/* результат у текстурі має бути premultiplied alpha */
	gs_blend_state_push();
	gs_blend_function_separate(GS_BLEND_SRCALPHA, GS_BLEND_INVSRCALPHA, GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);

	float w = (float)ctx->width - 20.0f;
	if (w >= 50.0f) {
		float x0 = 10.0f, y0 = 10.0f, h = 16.0f;

		/* кольори у форматі 0xAABBGGRR */
		draw_rect(solid, color, x0 - 2, y0 - 2, w + 4, h + 4, 0xC0000000);
		float lw = db_to_meter_x(ctx->level_db, w);
		if (lw >= 1.0f)
			draw_rect(solid, color, x0, y0, lw, h, ctx->talking ? 0xFF30D030 : 0xFF808080);
		draw_rect(solid, color, x0 + db_to_meter_x(ctx->low_db, w) - 1, y0 - 2, 2, h + 4, 0xFF00D0FF);
		draw_rect(solid, color, x0 + db_to_meter_x(ctx->high_db, w) - 1, y0 - 2, 2, h + 4, 0xFF3030FF);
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
	struct vec2 world_pivot[MAX_LAYERS];
	float world_angle[MAX_LAYERS];
	bool visible[MAX_LAYERS];
	resolve_layers(ctx, world_pivot, world_angle, visible);

	/* Сортування за Z (стабільне: при рівних Z — за номером шару) */
	int order[MAX_LAYERS];
	int count = 0;
	for (int i = 0; i < MAX_LAYERS; i++)
		if (visible[i])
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
	gs_eparam_t *image = gs_effect_get_param_by_name(effect, "image");

	const bool prev_srgb = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(true);
	gs_blend_state_push();
	gs_blend_function(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);

	for (int k = 0; k < count; k++) {
		int idx = order[k];
		const struct layer *l = &ctx->layers[idx];
		gs_texture_t *tex = l->image.image3.image2.image.texture;
		if (!tex)
			continue;

		gs_effect_set_texture_srgb(image, tex);
		gs_matrix_push();
		gs_matrix_translate3f(world_pivot[idx].x, world_pivot[idx].y, 0.0f);
		if (world_angle[idx] != 0.0f)
			gs_matrix_rotaa4f(0.0f, 0.0f, 1.0f, world_angle[idx]);
		gs_matrix_translate3f(-l->pivot_x, -l->pivot_y, 0.0f);
		while (gs_effect_loop(effect, "Draw"))
			gs_draw_sprite(tex, 0, l->image.image3.image2.image.cx, l->image.image3.image2.image.cy);
		gs_matrix_pop();
	}

	gs_blend_state_pop();
	gs_enable_framebuffer_srgb(prev_srgb);

	if (ctx->show_meter)
		render_debug(ctx, world_pivot, visible, order, count);
}

static void pngtuber_render(void *data, gs_effect_t *unused)
{
	struct pngtuber *ctx = data;
	UNUSED_PARAMETER(unused);

	const uint32_t w = ctx->width, h = ctx->height;
	if (!w || !h)
		return;

	if (!ctx->texrender)
		ctx->texrender = gs_texrender_create(GS_RGBA, GS_ZS_NONE);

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
	gs_eparam_t *image = gs_effect_get_param_by_name(effect, "image");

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

static obs_properties_t *pngtuber_properties(void *data)
{
	struct pngtuber *ctx = data;
	obs_properties_t *props = obs_properties_create();
	obs_property_t *p;
	char key[64];
	char label[64];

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

	p = obs_properties_add_float_slider(props, "threshold_low", T("ThresholdLow"), METER_MIN_DB, 0.0, 0.5);
	obs_property_float_set_suffix(p, " dB");
	obs_property_set_long_description(p, T("ThresholdLow.Description"));

	p = obs_properties_add_float_slider(props, "threshold_high", T("ThresholdHigh"), METER_MIN_DB, 0.0, 0.5);
	obs_property_float_set_suffix(p, " dB");
	obs_property_set_long_description(p, T("ThresholdHigh.Description"));

	p = obs_properties_add_int_slider(props, "hold_ms", T("HoldTime"), 0, 1000, 10);
	obs_property_int_set_suffix(p, " ms");

	obs_properties_add_bool(props, "show_meter", T("ShowMeter"));

	p = obs_properties_add_int_slider(props, "blink_chance", T("BlinkChance"), 1, 300, 1);
	obs_property_set_long_description(p, T("BlinkChance.Description"));

	p = obs_properties_add_int_slider(props, "blink_speed", T("BlinkSpeed"), 0, 20, 1);
	obs_property_set_long_description(p, T("BlinkSpeed.Description"));

	/* --- Полотно --- */
	p = obs_properties_add_int(props, "width", T("Width"), 16, 8192, 1);
	obs_property_int_set_suffix(p, " px");
	p = obs_properties_add_int(props, "height", T("Height"), 16, 8192, 1);
	obs_property_int_set_suffix(p, " px");

	/* --- Шари --- */
	struct dstr filter = {0};
	dstr_copy(&filter, T("ImageFiles"));
	dstr_cat(&filter, " (*.png *.jpg *.jpeg *.gif *.bmp *.tga *.webp);;");
	dstr_cat(&filter, T("AllFiles"));
	dstr_cat(&filter, " (*.*)");

	for (int i = 0; i < MAX_LAYERS; i++) {
		obs_properties_t *g = obs_properties_create();

		layer_key(key, sizeof(key), i, "file");
		obs_properties_add_path(g, key, T("Layer.File"), OBS_PATH_FILE, filter.array, NULL);

		layer_key(key, sizeof(key), i, "parent");
		p = obs_properties_add_list(g, key, T("Layer.Parent"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
		obs_property_list_add_int(p, T("None"), 0);
		for (int j = 0; j < MAX_LAYERS; j++) {
			if (j == i)
				continue;
			snprintf(label, sizeof(label), "%s %d", T("Layer"), j + 1);
			obs_property_list_add_int(p, label, j + 1);
		}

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
		layer_key(key, sizeof(key), i, "z");
		obs_properties_add_int(g, key, T("Layer.Z"), -100, 100, 1);

		layer_key(key, sizeof(key), i, "vis");
		p = obs_properties_add_list(g, key, T("Layer.Visibility"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
		obs_property_list_add_int(p, T("Vis.Hidden"), VIS_HIDDEN);
		obs_property_list_add_int(p, T("Vis.Always"), VIS_ALWAYS);
		obs_property_list_add_int(p, T("Vis.Talking"), VIS_TALKING);
		obs_property_list_add_int(p, T("Vis.Silent"), VIS_SILENT);
		obs_property_list_add_int(p, T("Vis.TalkingBlink"), VIS_TALKING_BLINK);
		obs_property_list_add_int(p, T("Vis.SilentBlink"), VIS_SILENT_BLINK);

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

		layer_key(key, sizeof(key), i, "rot");
		p = obs_properties_add_float_slider(g, key, T("Layer.Rot"), -180.0, 180.0, 0.5);
		obs_property_float_set_suffix(p, " °");
		layer_key(key, sizeof(key), i, "rfreq");
		p = obs_properties_add_float_slider(g, key, T("Layer.RotFreq"), 0.0, 5.0, 0.01);
		obs_property_float_set_suffix(p, " Hz");
		layer_key(key, sizeof(key), i, "ramp");
		p = obs_properties_add_float_slider(g, key, T("Layer.RotAmp"), 0.0, 180.0, 0.5);
		obs_property_float_set_suffix(p, " °");

		layer_key(key, sizeof(key), i, NULL);
		snprintf(label, sizeof(label), "%s %d", T("Layer"), i + 1);
		obs_properties_add_group(props, key, label, OBS_GROUP_CHECKABLE, g);
	}

	dstr_free(&filter);
	return props;
}

static void pngtuber_defaults(obs_data_t *settings)
{
	char key[64];

	obs_data_set_default_string(settings, "mic_source", "");
	obs_data_set_default_double(settings, "threshold_low", -40.0);
	obs_data_set_default_double(settings, "threshold_high", -30.0);
	obs_data_set_default_int(settings, "hold_ms", 200);
	obs_data_set_default_bool(settings, "show_meter", false);
	obs_data_set_default_int(settings, "blink_chance", 20);
	obs_data_set_default_int(settings, "blink_speed", 8);
	obs_data_set_default_int(settings, "width", 800);
	obs_data_set_default_int(settings, "height", 800);

	for (int i = 0; i < MAX_LAYERS; i++) {
		layer_key(key, sizeof(key), i, NULL);
		obs_data_set_default_bool(settings, key, i == 0);
		layer_key(key, sizeof(key), i, "parent");
		obs_data_set_default_int(settings, key, 0);
		layer_key(key, sizeof(key), i, "z");
		obs_data_set_default_int(settings, key, i);
		layer_key(key, sizeof(key), i, "vis");
		obs_data_set_default_int(settings, key, VIS_ALWAYS);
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
