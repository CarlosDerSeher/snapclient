#ifndef __SNAPCAST_PROTOCOL_PARSER_H__
#define __SNAPCAST_PROTOCOL_PARSER_H__

#include "snapcast.h"
#include "player.h" // needed for coded_type_t


typedef struct decoderData_s {
  uint32_t type;  // should be SNAPCAST_MESSAGE_CODEC_HEADER
                  // or SNAPCAST_MESSAGE_WIRE_CHUNK
  uint8_t *inData;
  tv_t timestamp;
  uint8_t *outData;
  uint32_t bytes;
  uint32_t capacity;  // allocated size of inData
} decoderData_t;

typedef int (*get_byte_callback_t)(void* connection_data, char* buffer);

typedef struct {
  get_byte_callback_t get_byte_function;
  void* get_byte_context;
} snapcast_protocol_parser_t;

typedef enum {
  PARSER_OK = 0,
  PARSER_RESTART_CONNECTION,
} parser_return_state_t;

// An Opus frame has up to 1275 bytes (RFC 6716, 3.2.1), plus the packet header
#define OPUS_BUFFER_STEP 1280

// Replaces the input buffer of decoderChunk (Opus only) with one of at least
// size bytes (none for 0). Its content is lost. Returns false and leaves it
// without a buffer if there is no memory.
bool decoder_chunk_reserve(decoderData_t* decoderChunk, uint32_t size);

parser_return_state_t parse_base_message(snapcast_protocol_parser_t* parser,
                                         base_message_t* base_message_rx);

// A wire chunk in two steps: the header (timestamp, size), then either the
// payload or a skip, so a chunk that is already too late to play isn't read
// into a buffer and decoded.
parser_return_state_t parse_wire_chunk_header(snapcast_protocol_parser_t* parser,
                                              base_message_t* base_message_rx,
                                              wire_chunk_message_t* wire_chnk);
parser_return_state_t parse_wire_chunk_payload(snapcast_protocol_parser_t* parser,
                                               base_message_t* base_message_rx,
                                               codec_type_t codec,
                                               pcm_chunk_message_t** pcmData,
                                               wire_chunk_message_t* wire_chnk,
                                               decoderData_t* decoderChunk);
// Reads the next len bytes of a wire chunk's payload. For FLAC, whose payload
// parse_wire_chunk_payload() leaves unread: the decoder takes it piece by piece.
parser_return_state_t parse_wire_chunk_data(snapcast_protocol_parser_t* parser,
                                            uint8_t* dest, uint32_t len);
parser_return_state_t parse_wire_chunk_skip(snapcast_protocol_parser_t* parser,
                                            wire_chunk_message_t* wire_chnk);

parser_return_state_t parse_codec_header_message(
    snapcast_protocol_parser_t* parser,
    bool* received_codec_header, codec_type_t* codec,
    char** codecPayload, uint32_t* codecPayloadLen);

parser_return_state_t parse_sever_settings_message(
    snapcast_protocol_parser_t* parser, base_message_t* base_message_rx,
    server_settings_message_t* server_settings_message);

parser_return_state_t parse_time_message(snapcast_protocol_parser_t* parser,
                                         base_message_t* base_message_rx,
                                         time_message_t* time_message_rx);

parser_return_state_t parser_skip_typed_message(snapcast_protocol_parser_t* parser,
                                                base_message_t* base_message_rx);

#endif  // __SNAPCAST_PROTOCOL_PARSER_H__
