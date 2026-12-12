/*
   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/

#ifndef RAOP_SINK_H
#define RAOP_SINK_H

#include <stdint.h>
#include <stdarg.h>

#define RAOP_SAMPLE_RATE	44100

typedef enum { 	RAOP_SETUP, RAOP_STREAM, RAOP_PLAY, RAOP_FLUSH, RAOP_METADATA, RAOP_ARTWORK, RAOP_PROGRESS, RAOP_STOP, RAOP_STALLED,
				RAOP_VOLUME, RAOP_TIMING,  // esphome-airplay: the commands only raop_cmd took are gone with it
				RAOP_SENDER,  // esphome-airplay: sender name (const char *), raised on ANNOUNCE
				RAOP_REMOTE,  // esphome-airplay: DACP-ID, Active-Remote (const char *, either may be NULL), sender address (u32_t), raised on ANNOUNCE
				RAOP_PACKET  // esphome-airplay: a packet that did not play normally (raop_packet_t), raised from the RTP thread
			} raop_event_t ;

// esphome-airplay: what happened to the packet of a RAOP_PACKET event
typedef enum { RAOP_PACKET_LOST, RAOP_PACKET_LATE, RAOP_PACKET_RECOVERED, RAOP_PACKET_UNDECODABLE } raop_packet_t;

typedef bool (*raop_cmd_cb_t)(raop_event_t event, ...);
typedef bool (*raop_cmd_vcb_t)(raop_event_t event, va_list args);
typedef void (*raop_data_cb_t)(const u8_t *data, size_t len, u32_t playtime);

// esphome-airplay: raop_sink_init/deinit and raop_disconnect belong to raop_sink.c, which is not vendored

#endif /* RAOP_SINK_H*/