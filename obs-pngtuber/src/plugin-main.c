#include <obs-module.h>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-pngtuber", "en-US")

MODULE_EXPORT const char *obs_module_description(void)
{
	return "Simple PNGTuber avatar source (voice-reactive sprite layers)";
}

extern struct obs_source_info pngtuber_source_info;
extern const char *const pngtuber_version;

bool obs_module_load(void)
{
	obs_register_source(&pngtuber_source_info);
	blog(LOG_INFO, "[pngtuber] plugin v%s loaded", pngtuber_version);
	return true;
}
