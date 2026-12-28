#include <obs-module.h>
#include <plugin-support.h>
#include <curl/curl.h>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("RizipMoonlightStream", "en-US")

extern struct obs_source_info moonlight_source_info;

bool obs_module_load(void)
{
	curl_global_init(CURL_GLOBAL_DEFAULT);
	obs_log(LOG_INFO, "plugin loaded successfully (version %s)", PLUGIN_VERSION);
	obs_register_source(&moonlight_source_info);
	return true;
}

void obs_module_unload(void)
{
	curl_global_cleanup();
	obs_log(LOG_INFO, "plugin unloaded");
}
