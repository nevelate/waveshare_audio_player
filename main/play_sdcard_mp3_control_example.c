/* Control with a touch pad playing MP3 files from SD Card

   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>

#include "esp_log.h"
#include "nvs_flash.h"

#include "aac_decoder.h"
#include "audio_common.h"
#include "audio_element.h"
#include "audio_event_iface.h"
#include "audio_pipeline.h"
#include "fatfs_stream.h"
#include "filter_resample.h"
#include "flac_decoder.h"
#include "i2s_stream.h"

#include "board.h"
#include "esp_peripherals.h"
#include "input_key_service.h"
#include "periph_adc_button.h"
#include "periph_button.h"
#include "periph_sdcard.h"
#include "periph_touch.h"

#include "sdcard_list.h"
#include "sdcard_scan.h"

#include "driver/i2s.h"

static const char *TAG = "SDCARD_MP3_CONTROL_EXAMPLE";

audio_pipeline_handle_t pipeline;
audio_element_handle_t i2s_stream_writer, flac_decoder, aac_decoder,
	fatfs_flac_stream_reader, fatfs_aac_stream_reader;
playlist_operator_handle_t sdcard_list_handle = NULL;

static audio_element_handle_t create_flac_decoder() {
	flac_decoder_cfg_t flac_cfg = DEFAULT_FLAC_DECODER_CONFIG();
	return flac_decoder_init(&flac_cfg);
}

static audio_element_handle_t create_aac_decoder() {
	aac_decoder_cfg_t aac_cfg = DEFAULT_AAC_DECODER_CONFIG();
	return aac_decoder_init(&aac_cfg);
}

void next_track(char **url) {
	int random = esp_random() % 400 - 200;
	if (random > 0) {
		sdcard_list_next(sdcard_list_handle, random, url);
	} else {
		sdcard_list_prev(sdcard_list_handle, -random, url);
	}
}

static esp_err_t input_key_service_cb(periph_service_handle_t handle,
									  periph_service_event_t *evt, void *ctx) {
	/* Handle touch pad events
		   to start, pause, resume, finish current song and adjust volume
		*/
	audio_board_handle_t board_handle = (audio_board_handle_t) ctx;
	int player_volume;
	audio_hal_get_volume(board_handle->audio_hal, &player_volume);
	ESP_LOGI(TAG, "[ * ] Volume level is %d %%", player_volume);

	if (evt->type == INPUT_KEY_SERVICE_ACTION_CLICK_RELEASE) {
		ESP_LOGI(TAG, "[ * ] input key id is %d", (int)evt->data);
		switch ((int)evt->data) {
		case INPUT_KEY_USER_ID_PLAY:
			ESP_LOGI(TAG, "[ * ] [Play] input key event");
			audio_element_state_t el_state =
				audio_element_get_state(i2s_stream_writer);
			switch (el_state) {
			case AEL_STATE_INIT:
				ESP_LOGI(TAG, "[ * ] Starting audio pipeline");
				audio_pipeline_run(pipeline);
				break;
			case AEL_STATE_RUNNING:
				ESP_LOGI(TAG, "[ * ] Pausing audio pipeline");
				audio_pipeline_pause(pipeline);
				break;
			case AEL_STATE_PAUSED:
				ESP_LOGI(TAG, "[ * ] Resuming audio pipeline");
				audio_pipeline_resume(pipeline);
				break;
			default:
				ESP_LOGI(TAG, "[ * ] Not supported state %d", el_state);
			}
			break;
		case INPUT_KEY_USER_ID_SET:
			ESP_LOGI(TAG, "[ * ] [Set] input key event");
			ESP_LOGI(TAG, "[ * ] Stopped, advancing to the next song");
			char *url = NULL;
			audio_pipeline_stop(pipeline);
			audio_pipeline_wait_for_stop(pipeline);
			audio_pipeline_terminate(pipeline);

			next_track(&url);

			ESP_LOGW(TAG, "URL: %s", url);
			audio_element_set_uri(fatfs_flac_stream_reader, url);
			audio_pipeline_reset_ringbuffer(pipeline);
			audio_pipeline_reset_elements(pipeline);
			audio_pipeline_run(pipeline);
			break;		
		}
	}

	return ESP_OK;
}

void sdcard_url_save_cb(void *user_data, char *url) {
	playlist_operator_handle_t sdcard_handle =
		(playlist_operator_handle_t)user_data;
	esp_err_t ret = sdcard_list_save(sdcard_handle, url);
	if (ret != ESP_OK) {
		ESP_LOGE(TAG, "Fail to save sdcard url to sdcard playlist");
	}
}

void app_main(void) {
	esp_log_level_set("*", ESP_LOG_WARN);
	esp_log_level_set(TAG, ESP_LOG_INFO);

	ESP_LOGI(TAG, "[1.0] Initialize peripherals management");
	esp_periph_config_t periph_cfg = DEFAULT_ESP_PERIPH_SET_CONFIG();
	esp_periph_set_handle_t set = esp_periph_set_init(&periph_cfg);

	ESP_LOGI(TAG, "[1.1] Initialize and start peripherals");
	audio_board_key_init(set);
	audio_board_sdcard_init(set, SD_MODE_SPI);

	ESP_LOGI(TAG,
			 "[1.2] Set up a sdcard playlist and scan sdcard music save to it");
	sdcard_list_create(&sdcard_list_handle);
	sdcard_scan(sdcard_url_save_cb, "/sdcard/music", 0,
				(const char *[]){"flac"}, 1, sdcard_list_handle);
	// sdcard_list_show(sdcard_list_handle);

	ESP_LOGI(TAG, "[ 2 ] Start codec chip");
	audio_board_handle_t board_handle = audio_board_init();
	audio_hal_ctrl_codec(board_handle->audio_hal, AUDIO_HAL_CODEC_MODE_DECODE,
						 AUDIO_HAL_CTRL_START);
	audio_hal_set_volume(board_handle->audio_hal, 80);
	audio_hal_enable_pa(board_handle->audio_hal, true);

	ESP_LOGI(TAG, "[4.0] Create audio pipeline for playback");
	audio_pipeline_cfg_t pipeline_cfg = DEFAULT_AUDIO_PIPELINE_CONFIG();
	pipeline = audio_pipeline_init(&pipeline_cfg);
	mem_assert(pipeline);

	ESP_LOGI(TAG, "[4.1] Create i2s stream to write data to codec chip");
	i2s_stream_cfg_t i2s_cfg = I2S_STREAM_CFG_DEFAULT();
	// i2s_cfg.use_alc = true;
	// i2s_cfg.volume = 24;
	i2s_cfg.type = AUDIO_STREAM_WRITER;
	i2s_cfg.buffer_len = 3600 * 2;
	i2s_cfg.task_stack = 3584 * 2;
	i2s_cfg.out_rb_size = 16 * 1024;
	i2s_cfg.stack_in_ext = true;
	i2s_cfg.chan_cfg.dma_desc_num = 6;
	i2s_cfg.chan_cfg.dma_frame_num = 312 * 2;
	i2s_cfg.expand_src_bits = I2S_BITS_PER_SAMPLE_24BIT;
	i2s_stream_writer = i2s_stream_init(&i2s_cfg);
	i2s_stream_set_clk(i2s_stream_writer, 48000, 24, 2);

	ESP_LOGI(TAG, "[ 3 ] Create and start input key service");
	input_key_service_info_t input_key_info[] = INPUT_KEY_DEFAULT_INFO();
	input_key_service_cfg_t input_cfg = INPUT_KEY_SERVICE_DEFAULT_CONFIG();
	input_cfg.handle = set;
	periph_service_handle_t input_ser = input_key_service_create(&input_cfg);
	input_key_service_add_key(input_ser, input_key_info, INPUT_KEY_NUM);
	periph_service_set_callback(input_ser, input_key_service_cb,
								(void *)board_handle);

	ESP_LOGI(TAG, "[4.2] Create decoders");
	flac_decoder = create_flac_decoder();
	// aac_decoder = create_aac_decoder();	

	ESP_LOGI(TAG, "[4.4] Create fatfs stream to read data from sdcard");
	char *url = NULL;
	sdcard_list_current(sdcard_list_handle, &url);
	fatfs_stream_cfg_t fatfs_cfg = FATFS_STREAM_CFG_DEFAULT();
	fatfs_cfg.type = AUDIO_STREAM_READER;
	fatfs_flac_stream_reader = fatfs_stream_init(&fatfs_cfg);
	audio_element_set_uri(fatfs_flac_stream_reader, url);

	// fatfs_aac_stream_reader = fatfs_stream_init(&fatfs_cfg);

	ESP_LOGI(TAG, "[4.5] Register all elements to audio pipeline");
	audio_pipeline_register(pipeline, fatfs_flac_stream_reader, "file");
	audio_pipeline_register(pipeline, flac_decoder, "flac");
	audio_pipeline_register(pipeline, i2s_stream_writer, "i2s");

	ESP_LOGI(TAG, "[4.6] Link it together "
				  "[sdcard]-->fatfs_stream-->flac_decoder-->i2s_"
				  "stream-->[codec_chip]");
	const char *link_tag[3] = {"file", "flac", "i2s"};
	audio_pipeline_link(pipeline, &link_tag[0], 3);

	ESP_LOGI(TAG, "[5.0] Set up  event listener");
	audio_event_iface_cfg_t evt_cfg = AUDIO_EVENT_IFACE_DEFAULT_CFG();
	audio_event_iface_handle_t evt = audio_event_iface_init(&evt_cfg);

	ESP_LOGI(TAG, "[5.1] Listen for all pipeline events");
	audio_pipeline_set_listener(pipeline, evt);

	ESP_LOGW(TAG, "[ 6 ] Press the keys to control music player:");
	ESP_LOGW(TAG, "      [Play] to start, pause and resume, [Set] next song.");
	ESP_LOGW(TAG, "      [Vol-] or [Vol+] to adjust volume.");

	while (1) {
		/* Handle event interface messages from pipeline
		   to set music info and to advance to the next song
		*/
		audio_event_iface_msg_t msg;
		esp_err_t ret = audio_event_iface_listen(evt, &msg, portMAX_DELAY);
		if (ret != ESP_OK) {
			ESP_LOGE(TAG, "[ * ] Event interface error : %d", ret);
			continue;
		}
		if (msg.source_type == AUDIO_ELEMENT_TYPE_ELEMENT) {
			// Set music info for a new song to be played
			if (msg.source == (void *)flac_decoder &&
				msg.cmd == AEL_MSG_CMD_REPORT_MUSIC_INFO) {
				audio_element_info_t music_info = {0};
				audio_element_getinfo(flac_decoder, &music_info);
				ESP_LOGI(TAG,
						 "[ * ] Received music info from flac decoder, "
						 "sample_rates=%d, bits=%d, ch=%d",
						 music_info.sample_rates, music_info.bits,
						 music_info.channels);
				audio_element_setinfo(i2s_stream_writer, &music_info);
				i2s_stream_set_clk(i2s_stream_writer, music_info.sample_rates, music_info.bits, music_info.channels); 
				continue;
			}
			// Advance to the next song when previous finishes
			if (msg.source == (void *)i2s_stream_writer &&
				msg.cmd == AEL_MSG_CMD_REPORT_STATUS) {
				audio_element_state_t el_state =
					audio_element_get_state(i2s_stream_writer);
				if (el_state == AEL_STATE_FINISHED) {
					ESP_LOGI(TAG, "[ * ] Finished, advancing to the next song");

					next_track(&url);

					ESP_LOGW(TAG, "URL: %s", url);
					/* In previous versions, audio_pipeline_terminal() was
					 * called here. It will close all the element task and when
					 * we use the pipeline next time, all the tasks should be
					 * restarted again. It wastes too much time when we switch
					 * to another music. So we use another method to achieve
					 * this as below.
					 */
					audio_element_set_uri(fatfs_flac_stream_reader, url);
					audio_pipeline_reset_ringbuffer(pipeline);
					audio_pipeline_reset_elements(pipeline);
					audio_pipeline_change_state(pipeline, AEL_STATE_INIT);
					audio_pipeline_run(pipeline);
				}
				continue;
			}
		}
	}

	ESP_LOGI(TAG, "[ 7 ] Stop audio_pipeline");
	audio_pipeline_stop(pipeline);
	audio_pipeline_wait_for_stop(pipeline);
	audio_pipeline_terminate(pipeline);

	audio_pipeline_unregister(pipeline, flac_decoder);
	audio_pipeline_unregister(pipeline, i2s_stream_writer);

	/* Terminate the pipeline before removing the listener */
	audio_pipeline_remove_listener(pipeline);

	/* Stop all peripherals before removing the listener */
	esp_periph_set_stop_all(set);
	audio_event_iface_remove_listener(esp_periph_set_get_event_iface(set), evt);

	/* Make sure audio_pipeline_remove_listener &
	 * audio_event_iface_remove_listener are called before destroying
	 * event_iface */
	audio_event_iface_destroy(evt);

	/* Release all resources */
	sdcard_list_destroy(sdcard_list_handle);
	audio_pipeline_deinit(pipeline);
	audio_element_deinit(i2s_stream_writer);
	audio_element_deinit(flac_decoder);
	periph_service_destroy(input_ser);
	esp_periph_set_destroy(set);
}
