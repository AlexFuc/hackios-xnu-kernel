/*
 * Synaptics TouchComm version 1 as the OnePlus 12's S3910 speaks it: the frame format, the identify and
 * application-info packets, and the touch report, whose layout the chip describes itself (command 0x25,
 * "get touch report config") as a list of entity codes and bit widths.
 *
 * Kept free of kernel headers so tools/syna_tcm_test.c can run it on a build machine. Written from the
 * protocol as the vendor driver uses it (OnePlusOSS sm8650 vendor/oplus/kernel/tp/hbp, synaptics_touchcom_*);
 * no code is taken from it.
 *
 * Framing on SPI, mode 0. The host writes [command][length, 16-bit little endian][payload]. The chip
 * answers a read (the host sends 0xff) with [0xa5][status or report code][length LE16][payload][0x5a];
 * when the first read did not cover the payload, every further read of the same message starts with
 * [0xa5][0x03] and continues where the last one stopped.
 */
#ifndef ANNIBALE_SYNA_TCM_PROTO_H
#define ANNIBALE_SYNA_TCM_PROTO_H

#define SYNA_MARKER                     0xa5
#define SYNA_PADDING                    0x5a
#define SYNA_HEADER                     4u

/* commands */
#define SYNA_CMD_IDENTIFY               0x02
#define SYNA_CMD_RESET                  0x04
#define SYNA_CMD_ENABLE_REPORT          0x05
#define SYNA_CMD_DISABLE_REPORT         0x06
#define SYNA_CMD_GET_APP_INFO           0x20
#define SYNA_CMD_GET_DYNAMIC_CONFIG     0x23
#define SYNA_CMD_SET_DYNAMIC_CONFIG     0x24
#define SYNA_CMD_GET_TOUCH_CONFIG       0x25
#define SYNA_CMD_REZERO                 0x27
#define SYNA_CMD_ENTER_DEEP_SLEEP       0x2c
#define SYNA_CMD_EXIT_DEEP_SLEEP        0x2d

/* status codes, answers to a command (below 0x10) */
#define SYNA_STATUS_IDLE                0x00
#define SYNA_STATUS_OK                  0x01
#define SYNA_STATUS_CONTINUED_READ      0x03
#define SYNA_STATUS_NO_REPORT           0x04
#define SYNA_STATUS_ACK                 0x07
#define SYNA_STATUS_RETRY               0x08
#define SYNA_STATUS_CMD_FAILED          0x09
#define SYNA_STATUS_PENDING             0x0d
#define SYNA_STATUS_NOT_IMPLEMENTED     0x0e
#define SYNA_STATUS_ERROR               0x0f

/* report codes (0x10 and up), sent unasked */
#define SYNA_REPORT_IDENTIFY            0x10
#define SYNA_REPORT_TOUCH               0x11

/* identify packet: mode 1 is the application firmware, the one with touch reports */
#define SYNA_MODE_APPLICATION           0x01

/* dynamic configuration field 0x11: 2 = the chip computes positions itself ("LBP", its default), 1 = it
 * only streams raw frames for the host's own algorithm ("HBP", what ColorOS switches it to) */
#define SYNA_DC_LBP_HBP                 0x11
#define SYNA_DC_LBP                     2u

/* object classification in a touch report */
#define SYNA_OBJECT_NONE                0       /* lifted, or never there */
#define SYNA_OBJECT_FINGER              1
#define SYNA_OBJECT_GLOVED              2
#define SYNA_OBJECT_STYLUS              3
#define SYNA_OBJECT_ERASER              4
#define SYNA_OBJECT_SMALL               5
#define SYNA_OBJECT_PALM                6
#define SYNA_OBJECT_EDGE                8
#define SYNA_OBJECT_HOVER               9

#define SYNA_MAX_OBJECTS                10u

static inline uint32_t
syna_le16(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}

/* A message's header; false when the first byte is not the marker (nothing is talking, or the bus is wrong). */
static inline bool
syna_header(const uint8_t *frame, uint8_t *code, uint32_t *length)
{
	if (frame[0] != SYNA_MARKER) {
		return false;
	}
	*code = frame[1];
	*length = syna_le16(frame + 2);
	return true;
}

/* Builds a command into out (room for 3 + payload_length bytes); returns its length. */
static inline uint32_t
syna_command(uint8_t *out, uint8_t command, const uint8_t *payload, uint32_t payload_length)
{
	out[0] = command;
	out[1] = (uint8_t)payload_length;
	out[2] = (uint8_t)(payload_length >> 8);
	for (uint32_t i = 0; i < payload_length; i++) {
		out[3 + i] = payload[i];
	}
	return 3 + payload_length;
}

struct syna_identify {
	uint8_t version, mode;
	char part[17];                  /* NUL-terminated */
	uint32_t build_id;
	uint32_t max_write;             /* bytes in one write, 0 = not said */
};

static inline bool
syna_parse_identify(const uint8_t *payload, uint32_t length, struct syna_identify *id)
{
	if (length < 24) {
		return false;
	}
	id->version = payload[0];
	id->mode = payload[1];
	for (int i = 0; i < 16; i++) {
		id->part[i] = (payload[2 + i] >= 0x20 && payload[2 + i] < 0x7f) ? (char)payload[2 + i] : 0;
	}
	id->part[16] = 0;
	id->build_id = (uint32_t)payload[18] | (uint32_t)payload[19] << 8 | (uint32_t)payload[20] << 16 |
	    (uint32_t)payload[21] << 24;
	id->max_write = syna_le16(payload + 22);
	return true;
}

struct syna_app_info {
	uint32_t version, status;       /* status 0: the application and its configuration are good */
	uint32_t max_touch_config, max_touch_report;
	uint32_t max_x, max_y, max_objects;
	uint32_t rows, cols;
};

/* Offsets: version 0, status 2, static/dynamic config sizes 4/6, config block 8, config size 10, largest
 * touch report config 12, largest touch report 14, customer config id 16..31, max_x 32, max_y 34,
 * objects 36, buttons 38, image rows 40, columns 42. */
static inline bool
syna_parse_app_info(const uint8_t *payload, uint32_t length, struct syna_app_info *info)
{
	if (length < 38) {
		return false;
	}
	info->version = syna_le16(payload + 0);
	info->status = syna_le16(payload + 2);
	info->max_touch_config = syna_le16(payload + 12);
	info->max_touch_report = syna_le16(payload + 14);
	info->max_x = syna_le16(payload + 32);
	info->max_y = syna_le16(payload + 34);
	info->max_objects = syna_le16(payload + 36);
	info->rows = length >= 42 ? syna_le16(payload + 40) : 0;
	info->cols = length >= 44 ? syna_le16(payload + 42) : 0;
	return true;
}

/* touch report configuration: control codes (no argument) */
#define SYNA_TC_END                     0x00
#define SYNA_TC_FOREACH_ACTIVE          0x01
#define SYNA_TC_FOREACH                 0x02
#define SYNA_TC_FOREACH_END             0x03
#define SYNA_TC_PAD                     0x04
/* entity codes, each followed by one byte: its width in bits */
#define SYNA_TC_TIMESTAMP               0x05
#define SYNA_TC_INDEX                   0x06
#define SYNA_TC_CLASSIFICATION          0x07
#define SYNA_TC_X                       0x08
#define SYNA_TC_Y                       0x09
#define SYNA_TC_Z                       0x0a
#define SYNA_TC_X_WIDTH                 0x0b
#define SYNA_TC_Y_WIDTH                 0x0c
#define SYNA_TC_ACTIVE_COUNT            0x18

struct syna_object {
	uint32_t status;                /* SYNA_OBJECT_* */
	uint32_t x, y, z, x_width, y_width;
};

/* Up to 32 bits from bit `offset` of the report, least significant first; 0 past its end. */
static inline uint32_t
syna_bits(const uint8_t *report, uint32_t report_length, uint32_t offset, uint32_t bits)
{
	uint32_t value = 0, done = 0;

	if (bits == 0 || bits > 32 || (uint64_t)offset + bits > (uint64_t)report_length * 8) {
		return 0;
	}
	while (done < bits) {
		uint32_t shift = offset % 8, take = 8 - shift;

		if (take > bits - done) {
			take = bits - done;
		}
		value |= (uint32_t)((report[offset / 8] >> shift) & ((1u << take) - 1)) << done;
		offset += take;
		done += take;
	}
	return value;
}

/* Where the loop that starts at config[start] ends: the index just past its FOREACH_END (or the end). */
static inline uint32_t
syna_config_loop_end(const uint8_t *config, uint32_t config_length, uint32_t start)
{
	uint32_t i = start;

	while (i < config_length) {
		uint8_t code = config[i++];

		if (code == SYNA_TC_FOREACH_END) {
			return i;
		}
		if (code == SYNA_TC_END) {
			return config_length;
		}
		if (code > SYNA_TC_PAD) {
			i++;            /* every entity has its width after it */
		}
	}
	return config_length;
}

/*
 * Reads a touch report by its configuration into objects[0 .. max_objects-1] (cleared first: an object the
 * report does not mention is not touching). Returns the number of objects the report said were active,
 * or, without such a field, how many it described; -1 for a configuration that cannot be followed.
 * The loops follow the vendor driver's: FOREACH_ACTIVE repeats its body for as many objects as the
 * active-count field said (or, without one, until the report runs out), FOREACH for every object slot.
 */
static inline int
syna_parse_touch(const uint8_t *config, uint32_t config_length, const uint8_t *report, uint32_t report_length,
    struct syna_object *objects, uint32_t max_objects)
{
	uint32_t idx = 0, offset = 0, object = 0, loop_start = 0, looped = 0, described = 0;
	uint32_t active = 0, steps = 0;
	bool active_only = false, have_count = false, in_loop = false;

	if (max_objects == 0 || max_objects > SYNA_MAX_OBJECTS) {
		max_objects = SYNA_MAX_OBJECTS;
	}
	for (uint32_t i = 0; i < max_objects; i++) {
		objects[i] = (struct syna_object){ 0 };
	}
	while (idx < config_length) {
		uint8_t code = config[idx++];
		uint32_t bits = 0, value = 0;

		if (++steps > 4096) {
			return -1;      /* a loop whose body reads nothing */
		}
		switch (code) {
		case SYNA_TC_END:
			goto done;
		case SYNA_TC_FOREACH_ACTIVE:
		case SYNA_TC_FOREACH:
			active_only = code == SYNA_TC_FOREACH_ACTIVE;
			object = 0;
			looped = 0;
			loop_start = idx;
			in_loop = true;
			if (active_only && have_count && active == 0) {
				idx = syna_config_loop_end(config, config_length, idx);
				in_loop = false;
			}
			continue;
		case SYNA_TC_FOREACH_END:
			if (!in_loop) {
				continue;
			}
			looped++;
			if (looped > described) {
				described = looped;
			}
			object++;
			if (active_only) {
				if (have_count ? looped < active : offset < report_length * 8) {
					idx = loop_start;
				} else {
					in_loop = false;
				}
			} else if (object < max_objects) {
				idx = loop_start;
			} else {
				in_loop = false;
			}
			if (looped > 64) {
				return -1;
			}
			continue;
		case SYNA_TC_PAD:
			offset = (offset + 7) / 8 * 8;
			continue;
		default:
			break;
		}
		if (idx >= config_length) {
			return -1;      /* an entity without its width */
		}
		bits = config[idx++];
		value = syna_bits(report, report_length, offset, bits);
		offset += bits;
		switch (code) {
		case SYNA_TC_INDEX:
			object = value;
			break;
		case SYNA_TC_ACTIVE_COUNT:
			active = value;
			have_count = true;
			break;
		case SYNA_TC_CLASSIFICATION:
		case SYNA_TC_X:
		case SYNA_TC_Y:
		case SYNA_TC_Z:
		case SYNA_TC_X_WIDTH:
		case SYNA_TC_Y_WIDTH:
			if (object < max_objects) {
				struct syna_object *o = &objects[object];

				if (code == SYNA_TC_CLASSIFICATION) {
					o->status = value;
				} else if (code == SYNA_TC_X) {
					o->x = value;
				} else if (code == SYNA_TC_Y) {
					o->y = value;
				} else if (code == SYNA_TC_Z) {
					o->z = value;
				} else if (code == SYNA_TC_X_WIDTH) {
					o->x_width = value;
				} else {
					o->y_width = value;
				}
			}
			break;
		default:
			break;          /* timestamps, gestures, noise state...: only their width matters here */
		}
	}
done:
	return (int)(have_count ? active : described);
}

#endif /* ANNIBALE_SYNA_TCM_PROTO_H */
