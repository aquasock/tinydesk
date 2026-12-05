/*
 * td_sysinfo.h - optional platform information and services supplied by the
 * port. Apps use these so they stay portable; any NULL member shows "n/a".
 */
#ifndef TD_SYSINFO_H
#define TD_SYSINFO_H

#include <stdbool.h>
#include <stdint.h>

#include "td_screen.h"
#define TD_FS_READ   0
#define TD_FS_WRITE  1
#define TD_FS_LIST   2
#define TD_FS_EXISTS 3
#define TD_FS_REMOVE 4

    /* Minimal filesystem access for the Files app. */
typedef struct
{
    const char *root;   /* starting directory, e.g. "/fs" */

        /* Call fn once per entry of dir (not "." or ".."). Returns the number of
     * entries or -1 on error. */
    int (*list)(const char *dir,
                void (*fn)(const char *name, bool is_dir, uint32_t size, void *user),
                void *user);

        /* Read up to cap bytes from the start of a file. Returns bytes read or -1. */
    int (*read)(const char *path, char *buf, int cap);

        /* Delete a file, or a directory with everything in it. Returns 0 on
     * success. */
    int (*remove)(const char *path);

        /* Create a directory. Returns 0 on success. */
    int (*mkdir)(const char *path);

        /* Create or replace a file with len bytes of data. Returns 0 on success. */
    int (*write)(const char *path, const char *data, int len);

        /* Rename or move a file or directory. Returns 0 on success. */
    int (*rename)(const char *from, const char *to);

        /* Returns 1 if the path exists (0 otherwise). */
    int (*exists)(const char *path);

        /* Optional: read up to cap bytes starting offset bytes into a file, for
     * files too large to read at once (the Image Viewer). Returns the bytes
     * read (0 at the end of the file) or -1. */
    int (*read_at)(const char *path, uint32_t offset, char *buf, int cap);

        /* Optional: add len bytes to the end of a file (made if missing), for
     * copying files too large to hold in memory. Returns 0 on success. */
    int (*append)(const char *path, const char *data, int len);
} td_fs_ops_t;

    /* ------------------------------------------------------------ network */

typedef struct
{
    bool wifi_up;              /* associated and has an IP address */
    char ssid[33];
    int rssi;                  /* dBm */
    char wifi_ip[16];
    bool eth_present;          /* Ethernet hardware enabled */
    bool eth_up;
    char eth_ip[16];
    bool busy;                 /* a scan / connect / disconnect is running */
    char message[64];          /* outcome of the last operation */
    bool ap_up;                /* the board's own access point is on */
    char ap_ssid[33];
    char ap_ip[16];
    int ap_clients;
} td_net_status_t;

    /* The board's own Wi-Fi access point (STA+AP), for Telnet and SSH when
 * there is no other network. */
enum
{
    TD_AP_OFF = 0,
    TD_AP_ON = 1,
    TD_AP_AUTO = 2             /* on while there is no network */
};

typedef struct
{
    int mode;                  /* TD_AP_OFF, TD_AP_ON or TD_AP_AUTO */
    char ssid[33];             /* 1 to 32 characters */
    char password[65];         /* WPA2: 8 to 63 characters */
} td_wifi_ap_conf_t;

enum
{
    TD_SERVER_SSH = 0,
    TD_SERVER_FTP = 1
};

typedef struct
{
    char ssid[33];
    int rssi;
    bool secure;               /* needs a password */
    bool saved;                /* credentials are stored */
} td_wifi_ap_t;

    /* Network control for the Network app and the taskbar icon. Everything
 * returns at once; slow work runs in the background and its outcome shows
 * up in status(). */
typedef struct
{
    void (*status)(td_net_status_t *out);
    bool (*scan)(void);
      /* Results of the last scan; -1 while a scan is still running. */
    int (*scan_results)(td_wifi_ap_t *out, int max);
      /* Connect (password NULL: use the saved one). The network is saved. */
    bool (*connect)(const char *ssid, const char *password);
    bool (*disconnect)(void);
      /* Forget a saved network; false (with a status message) when the
     * current user may not. */
    bool (*forget)(const char *ssid);

        /* Servers (optional): which = TD_SERVER_SSH or TD_SERVER_FTP.
     * server_status returns true while running; server_set works in the
     * background and reports in status().message. */
    bool (*server_status)(int which, int *port, int *clients);
    bool (*server_set)(int which, bool on);

        /* Remote desktop over Telnet (optional). */
    bool (*telnet_enabled)(void);
    void (*telnet_enable)(bool on);
      /* Address of the connected Telnet client, or NULL. */
    const char *(*telnet_peer)(void);

        /* The access point (optional). ap_set saves and applies it; false
     * (with a status message) for a bad name or password, or when the
     * current user may not. */
    bool (*ap_get)(td_wifi_ap_conf_t *out);
    bool (*ap_set)(const td_wifi_ap_conf_t *conf);
} td_net_ops_t;

    /* ------------------------------------------------------------- displays */

    /* Where a display's terminal is (Settings -> Displays). Display 1 is the
 * HAL's terminal: the board's own link, or a Telnet client while one is
 * logged in. Display 2 (td_screen2_attach) is off, a Telnet client or a
 * terminal on a second serial port. Two Telnet displays take two
 * clients at once. */
enum
{
    TD_DISPLAY_OFF = 0,
    TD_DISPLAY_BOARD = 1,    /* the board's own link (USB serial, UART, LCD) */
    TD_DISPLAY_TELNET = 2,
    TD_DISPLAY_SERIAL = 3,   /* a second serial port (a USB-serial adapter on spare pins) */
    TD_DISPLAY_SOURCES = 4
};

typedef struct
{
      /* Can display (0 or 1) use src? (Not: no such port or pins.) */
    bool (*source_available)(int display, int src);
    int (*source)(int display);
    void (*set_source)(int display, int src);   /* saved; applies at once */
      /* A label for src ("USB serial", "LCD", "Serial 2: UART1, TX 17 / RX 18"). */
    const char *(*source_label)(int src);
      /* What display shows now ("192.168.1.5 (root)", "waiting for a
     * client", "no terminal answers"). */
    void (*status)(int display, char *buf, int cap);
      /* Keep the layout (td_screens_set_layout) for the next start. */
    void (*save_layout)(const td_screens_layout_t *layout);
      /* Orientation in degrees (0, 90, 180, 270), or -1 when the display's
     * terminal decides it (a PuTTY window). set_rotation saves it; it
     * applies at the next start. Optional. */
    int (*rotation)(int display);
    bool (*set_rotation)(int display, int degrees);
} td_display_ops_t;

    /* ---------------------------------------------------------------- mouse */

    /* Pointer settings of a mouse the board reads itself, in percent. */
typedef struct
{
    int speed;       /* 100: 8 mouse counts a column, 16 a row */
    int accel;       /* 0: none; 100: fast moves go up to 4 times as far */
    int precision;   /* 0: none; 100: slow moves go 0.4 times as far */
} td_mouse_settings_t;

typedef struct
{
      /* What is attached, e.g. "USB mouse 04ca:00bd, with its wheel"; false
     * when nothing is. */
    bool (*status)(char *buf, int cap);
    void (*get)(td_mouse_settings_t *s);
      /* Apply at once and save; false when saving failed. */
    bool (*set)(const td_mouse_settings_t *s);
} td_mouse_ops_t;

    /* -------------------------------------------------------------- keyboard */

    /* Settings of a keyboard the board reads itself. */
typedef struct
{
    int layout;      /* index of layout_name() */
    int delay_ms;    /* before a held key repeats */
    int rate;        /* repeats a second */
} td_keyboard_settings_t;

typedef struct
{
      /* What is attached, e.g. "USB keyboard"; false when nothing is. */
    bool (*status)(char *buf, int cap);
    void (*get)(td_keyboard_settings_t *s);
      /* Apply at once and save; false when saving failed. */
    bool (*set)(const td_keyboard_settings_t *s);
      /* The layouts' names ("US (English)", "German"...); NULL past the last. */
    const char *(*layout_name)(int i);
} td_keyboard_ops_t;

    /* -------------------------------------------------- on-glass controls */

/*
 * The colours a board paints its own controls on the glass in, where those
 * controls live outside the desktop's framebuffer -- this port's two margin
 * columns and its bottom strip.
 *
 * A NAMED PRESET RATHER THAN A COLOUR PICKER, because the three values have to
 * agree with each other: a face, a border that reads as a border against that
 * face, and a label that reads against both. Handing an app three independent
 * colour wheels would let it build a combination that cannot be read, so the
 * presets belong to the board that knows what its own glass looks like.
 *
 * The board chooses how many presets to offer; Settings cycles through them by
 * name, which is the same control it uses for the desktop theme.
 */
typedef struct
{
      /* How many presets the board offers. 0 or absent: no setting. */
    int (*count)(void);
      /* A preset's name, e.g. "Slate" or "Amber". NULL out of range. */
    const char *(*name)(int index);
      /* The preset in use. */
    int (*get)(void);
      /* Change it. False when the board could not store the choice; the
     * colour itself may still have been applied, so a caller should not treat
     * false as "nothing happened" -- it means "not remembered". */
    bool (*set)(int index);
} td_margin_ops_t;

    /* --------------------------------------------------------------- drives */

typedef struct
{
    char label[24];              /* "SD card" */
    char path[48];               /* where it is in td_sysinfo()->fs (a real path, "/fs/sd") */
    bool removable;
    uint64_t total, free;        /* bytes; 0: not known */
} td_drive_t;

    /* ------------------------------------------------------------ batteries */

enum
{
    TD_BATT_UNKNOWN = 0,         /* no reading yet, or the gauge is not settled */
    TD_BATT_DISCHARGING,
    TD_BATT_CHARGING,
    TD_BATT_FULL,
};

typedef struct
{
    char label[24];              /* "Battery"; a board may have more than one */
    int percent;                 /* 0..100, or -1 while unknown */
    int millivolts;              /* 0 while unknown */
    int state;                   /* TD_BATT_* */
    int ntc_millivolts;          /* the cell's thermistor raw voltage, 0 when
                                  * the board has none. Always the honest
                                  * figure: a board that does not know the
                                  * thermistor's part or the excitation current
                                  * can report this and nothing more, and must
                                  * not invent a temperature from it. */
    int ntc_tenths_c;            /* the same reading as a temperature, in
                                  * tenths of a degree, or TD_NTC_* below. Only
                                  * for a board that knows its thermistor: the
                                  * two must agree, since this is the voltage
                                  * converted rather than measured twice. */
} td_battery_t;

 /* Values for ntc_tenths_c that are not temperatures. */
#define TD_NTC_NONE      (-1000)  /* no reading: no thermistor, or a fault */
#define TD_NTC_NOT_TEMP  (-1001)  /* a voltage, but the pin is not in battery-
                                   * thermistor mode, so it is not the cell's
                                   * temperature */

    /* ------------------------------------------------------------------ GPS */

/* Fix quality, from the receiver's own GGA quality field. 0 means no fix at
 * all, and that is a state to show rather than a fault to hide: a receiver
 * indoors is working perfectly and cannot fix, which are different things. */
enum
{
    TD_GPS_FIX_NONE = 0,
    TD_GPS_FIX_GPS = 1,          /* plain GPS fix */
    TD_GPS_FIX_DGPS = 2,         /* differential */
    TD_GPS_FIX_PPS = 3,
    TD_GPS_FIX_RTK = 4,          /* real-time kinematic, floating */
    TD_GPS_FIX_FRTK = 5,         /* real-time kinematic, fixed */
    TD_GPS_FIX_DR = 6,
};

/* A snapshot of the receiver.
 *
 * POSITION IS IN 1e-7 DEGREES, NOT FLOATS, and the units are the point: the
 * receiver sends 4 decimal places of arc-minute, which is about 1.7e-6 degrees,
 * so 1e-7 units carry more resolution than the data and lose nothing. Integers
 * keep this struct usable from a task that has no floating point, and make the
 * app's formatting exact rather than dependent on printf's rounding. The range
 * is well inside int32: 180e7 is 1.8e9 against a 2.147e9 ceiling.
 *
 * EVERY READING HAS A `have_` FLAG, for the same reason the NMEA parser does:
 * a receiver without a fix sends empty fields, and an empty field read as zero
 * is a valid-looking position off the coast of Africa. */
typedef struct
{
    bool receiver_open;          /* the port has the rail and the UART up */
    char model[24];              /* "MIA-M10Q" when the receiver identified
                                  * itself, else empty. Not every unit answers
                                  * the identification poll (GPS-003). */

    bool time_valid;             /* UTC below is usable */
    int hour, minute, second;
    bool date_valid;
    int year, month, day;

    int fix;                     /* TD_GPS_FIX_*, 0 for no fix */
    int sats_used;               /* in the fix; 0 when there is none */
    int sats_in_view;            /* the antenna can hear, whether or not a
                                  * fix is possible; 0 when nothing is known.
                                  * The honest number indoors. */
    bool hdop_valid;             /* false when the field is empty, and also
                                  * when it carries the 99.99 no-fix sentinel */
    int hdop_x100;               /* HDOP in hundredths, e.g. 92 for 0.92 */

    bool have_pos;
    int32_t lat_e7, lon_e7;      /* 1e-7 degrees, north and east positive */

    bool have_alt;
    int32_t alt_cm;              /* above mean sea level */

    bool have_speed;
    int32_t speed_mm_s;

    bool have_course;
    int32_t course_mdeg;

    unsigned sentences;          /* sentences parsed since the window opened */
    unsigned checksum_errors;
} td_gps_t;

typedef struct
{
        /* Power the receiver and start parsing. False when the board has no
     * receiver or its rail or UART will not come up; `*why` then holds a
     * short reason worth showing.
     *
     * THE PORT DECIDES WHEN TO POWER THE RECEIVER, and this pair exists so that
     * a window can. Calling start() twice is not an error; the second call is
     * expected when a window is reopened. A board that wants the receiver on all
     * the time ignores stop() and keeps it running. */
    bool (*start)(const char **why);
    void (*stop)(void);

        /* The latest snapshot. False when the receiver is not running. Cheap:
     * the port parses on its own task and this copies the last result, so a
     * window may call it every tick without owning a UART or blocking. */
    bool (*status)(td_gps_t *out);

        /* Set the watch's clock from the receiver's current UTC. False when the
     * receiver has not reported a usable time yet, or when the port refused.
     *
     * THIS IS WHY THE BUTTON IS WORTH HAVING: on a board that writes the time
     * through to its RTC, a clock set here survives a power cycle, so a watch
     * held up outdoors gets an accurate clock with no network at all (GPS-005).
     * A port that applies the time only to the running system may still return
     * true; the RTC survival is a property of the port, not of this call.
     *
     * OPTIONAL: NULL on a board with no clock to set, and the app then shows no
     * button rather than one that cannot work. */
    bool (*set_time)(void);
} td_gps_ops_t;

    /* ------------------------------------------------------------ the IMU */

/*
 * One reading, in the units the sensors use. Acceleration in g (a device at
 * rest reads about 1.00 on whichever axis points down); orientation in degrees
 * where the part provides it.
 */
typedef struct
{
    bool accel_valid;
    float ax, ay, az;          /* g */

    bool ori_valid;           /* the firmware computed orientation itself */
    float heading, pitch, roll;   /* degrees */

      /* Tilt derived FROM GRAVITY, always available when accel_valid: the angle
     * each axis is off vertical. These are what a person means by "which way is
     * it pointing", and unlike heading they need no magnetometer, so a board
     * with only an accelerometer can still show them.
     *
     * HEADING IS NOT AMONG THEM, and cannot be: rotation about the gravity axis
     * leaves gravity unchanged, so no accelerometer can see it. A part that
     * offers the fusion quaternion can, which is what ori_valid is for. */
    bool tilt_valid;
    float tilt_pitch, tilt_roll;  /* degrees, -180..180 */

      /* "Which way is it pointing", in the words a WEARER would use: FACE UP,
     * FACE DOWN, TILT UP, TILT DOWN, TILT LEFT, TILT RIGHT, or TILTED. Filled by
     * the port from the acceleration above, because turning that vector into a
     * word is a data question and not a drawing one -- and because the shell and
     * the window should never disagree about what the watch is doing. */
    char posture[16];

    uint32_t accel_samples;   /* since start: a frozen count means a dead link */
    char part[24];            /* "BHI260AP" */
    char version[32];         /* firmware kernel version */

      /* GESTURE LEARNING, when the port has a learning engine. A board without
     * one leaves learn_available false and the window shows no gesture section
     * at all, rather than a button that cannot work.
     *
     * PROGRESS IS NOT MONOTONIC and the reason says why. The engine counts
     * repetitions of what it thinks is one movement, and when it decides the
     * next repetition is a DIFFERENT movement it drops back to 0 -- so a bar
     * that only climbs is lying, and a wearer watching it fall needs to be told
     * that it means "that repetition did not match", not "the sensor broke".
     * learn_reason carries the engine's own vocabulary: 0 progressing,
     * 1 interrupted by a non-repetitive activity, 2 interrupted because no
     * significant movement was detected.
     *
     * learn_ok is meaningful only once learn_active has gone back to false: it
     * is the result of the pass that just finished, and it stays set until the
     * next one begins. */
    bool learn_available;
    bool learn_active;        /* a learning pass is running now */
    bool learn_ok;            /* the last pass produced a pattern */
    int learn_progress;       /* 0..100 */
    int learn_reason;         /* 0 progressing, 1 non-repetitive, 2 no movement */
} td_imu_t;

/*
 * The inertial sensor, for an app that shows it live. Same contract as
 * td_gps_ops_t: every call returns at once, the port does the work, and the
 * window polls.
 *
 * START AND STOP ARE A PAIR BECAUSE THE PART IS EXPENSIVE. Bringing up a
 * BHI260AP means uploading ~121 KB of firmware into it, so start() is lazy --
 * it does nothing on the second call -- and stop() turns the sensor off so that
 * a part nobody is reading does not fill its FIFO. A port may keep the firmware
 * loaded after stop(); this one does.
 *
 * NOTHING HERE BLOCKS FOR LONG, deliberately. The firmware upload takes seconds
 * on the first start(), which is why a window calls start() from its own tick
 * rather than during launch.
 */
typedef struct
{
    bool (*start)(const char **why);
    void (*stop)(void);

      /* Copy the latest reading. False when the sensor is not running or has
     * not produced a sample yet. Cheap enough for a window's tick.
     *
     * IT FILLS `out` WHETHER OR NOT IT RETURNS TRUE -- every field, zeroed where
     * there is nothing to report. A caller must not have to tell "no reading"
     * from "no news" to read the learning status: the tick that ends a learning
     * pass takes the sensors down to write the pattern, so it can legitimately
     * have a result to report and no sample to show, and a window that skipped
     * the struct on a false return would strand its button on "Stop". */
    bool (*latest)(td_imu_t *out);

      /* Learn a gesture from the wearer. OPTIONAL, and NULL on a board with no
     * learning engine; the window then draws no Learn button.
     *
     * BOTH RETURN AT ONCE. A learning pass is a state machine the port advances
     * inside latest(), not a blocking call, because a pass lasts as long as the
     * wearer keeps repeating a motion -- seconds to a minute -- and the window
     * cannot stop drawing for that. begin() returns false when there is no
     * engine, the part refuses, or a pass is already running.
     *
     * cancel() abandons a pass in progress and leaves the sensor usable. It is
     * what the Stop button calls, and what a window calls when it closes with a
     * pass running -- a wearer who walks away from an open window must not leave
     * the engine training in the background. */
    bool (*learn_begin)(void);
    void (*learn_cancel)(void);

      /* WHAT A STORED GESTURE OPENS, AND THE WATCH THAT FIRES IT. OPTIONAL like
     * the pair above; a board with a learning engine but no app launcher leaves
     * these NULL and the window draws no mapping section.
     *
     * ONE STORED GESTURE FOR NOW. slot 0 is the gesture the Learn button
     * produces, and these describe what it does -- the port's store already
     * carries a name and a switch per record, so a collection is a matter of
     * adding the UI, not a change of format.
     *
     * gapp() / garmed() / gset() act on the stored gesture. gset() writes it to
     * flash and returns false when that fails, because a mapping that survives
     * only until the next boot is worse than one that refused.
     *
     * arm() starts watching and honours each pattern's own switch; disarm()
     * stops. detect() advances the watch and reports a gesture that has STARTED
     * -- an edge, not a level, because the engine repeats a match on every frame
     * for as long as the wearer keeps moving. A window that ignores this and
     * acts on every match will launch the app dozens of times per gesture. */
    const char *(*gapp)(void);
    bool (*garmed)(void);
    bool (*gset)(const char *app, bool armed);
    void (*arm)(void);
    void (*disarm)(void);
    bool (*detect)(char *app_out, int cap);
} td_imu_ops_t;

    /* --------------------------------------------------------- USB-C port */

/*
 * The USB-C port's role, for the USB page in Settings: NORMAL (the PC sees the
 * board -- its console, flashing) or OTG HOST (the board drives USB devices
 * plugged into it). On a board whose one port does both, the two exclude each
 * other: while it is a host the PC cannot see the board at all, and getting
 * back means a restart. So the role is SAVED here and APPLIED at the next
 * restart, and the page shows both what is saved and what is running.
 *
 * In host mode the board may support several device classes -- a USB-C audio
 * DAC first, a game controller later -- each enabled separately; a class that
 * is enabled is opened by the port when its device is plugged in.
 *
 * Every call returns at once. Device-wide, not per user: this is a property of
 * the hardware, not of who is logged in. NULL in td_sysinfo_t on a board with
 * no switchable port, and Settings then shows no USB page.
 */
typedef struct
{
    bool (*host_saved)(void);          /* the role the next restart applies */
    bool (*host_running)(void);        /* the role in effect now */
    bool (*set_host)(bool host);       /* save the role; false if refused */

        /* Device classes for host mode, 0..devices()-1. */
    int (*devices)(void);
    const char *(*device_name)(int i);           /* "USB-C DAC" */
    bool (*device_enabled)(int i);               /* saved setting */
    bool (*set_device_enabled)(int i, bool on);  /* save; applies at restart */

        /* One short line on what is attached now, e.g. "USB-C DAC: KM-HIFI-384KHZ"
     * or "nothing attached"; written to out, at most cap bytes. */
    void (*status)(char *out, int cap);

    void (*restart)(void);             /* apply the saved role now */
} td_usb_ops_t;

    /* ------------------------------------------------------------ Bluetooth */

    /* Bluetooth keyboards and mice, for the Bluetooth app and the bt command.
 * The shape comes from aquasock's TinyTang port (tinydesk issue #7) and has
 * td_net_ops_t's contract: every call returns at once, slow work runs in
 * the background, and its outcome shows up in status(). Paired devices
 * live in slots: one keyboard, one mouse, one combo (keyboard and pointer
 * in one device), and one controller (a gamepad). Their keys, clicks and
 * sticks reach the desktop through the port's normal input path, as a
 * terminal's would. Addresses are least significant byte first.
 *
 * The controller slot exists because a gamepad used to have nowhere to go
 * but the keyboard slot, which then held the keyboard's place: the scan list
 * offered any HID device to any slot, and a controller advertising the HID
 * service but no keyboard appearance is exactly that. A device whose
 * appearance says joystick or gamepad now has a slot of its own to belong
 * to, and the other slots do not offer it. */
enum
{
    TD_BT_SLOT_KEYBOARD = 0,
    TD_BT_SLOT_MOUSE = 1,
    TD_BT_SLOT_COMBO = 2,
    TD_BT_SLOT_CONTROLLER = 3,
    TD_BT_SLOTS = 4
};
#define TD_BT_NAME_LEN    24
#define TD_BT_ADDR_LEN    6
#define TD_BT_MAX_DEVICES 24
#define TD_BT_MESSAGE_LEN 64

    /* One slot: what is connected to it now, and what is paired to it. */
typedef struct
{
    const char *state;           /* idle, connecting, pairing, discovering, ready, waiting */
    bool active;                 /* not idle: addr and name are set */
    bool ready;                  /* connected and delivering input */
    bool connected;              /* the same as ready */
    uint8_t addr[TD_BT_ADDR_LEN];
    char name[TD_BT_NAME_LEN];
    bool boot_protocol;          /* HID boot protocol rather than report protocol */
    uint32_t reports;            /* input reports delivered */
    bool paired;                 /* a pairing is stored for this slot */
    uint8_t paired_addr[TD_BT_ADDR_LEN];
    char paired_name[TD_BT_NAME_LEN];
    bool reconnects;             /* reconnects by itself when it advertises */
    char last[TD_BT_MESSAGE_LEN + 32];   /* its latest event, in words */
} td_bt_slot_t;

typedef enum
{
    TD_BT_RADIO_OFF,             /* started by a scan, or at start when devices are paired */
    TD_BT_RADIO_STARTING,
    TD_BT_RADIO_UP,
    TD_BT_RADIO_FAILED           /* see enable_error */
} td_bt_radio_t;

    /* Everything the radio is doing; status() never blocks or starts
 * anything, so a window may call it from its tick. */
typedef struct
{
    td_bt_radio_t radio;
    bool radio_up;               /* the stack is running */
    int enable_error;            /* the stack's error while radio is FAILED */
    uint32_t stack_heap;         /* heap the stack took at start (0: not known) */
    const char *pairings;        /* where and how the pairings are kept, in words (NULL: not said) */
    bool busy;                   /* a scan, pair or connect is running */
    bool job_failed;             /* the last operation failed */
    char message[TD_BT_MESSAGE_LEN];   /* outcome of the last operation */
    uint32_t scan_ms_left;       /* while a scan runs, how long it has left */
    int paired;                  /* slots holding a pairing */
    int connected;               /* slots delivering input now */
    bool wifi_exclusive;         /* this board cannot run Bluetooth and Wi-Fi at once */
    td_bt_slot_t slot[TD_BT_SLOTS];
} td_bt_status_t;

typedef enum
{
    TD_BT_KIND_OTHER,            /* gave a name but advertises no HID service */
    TD_BT_KIND_HID,              /* advertises the HID service */
    TD_BT_KIND_KEYBOARD,         /* HID appearance: keyboard */
    TD_BT_KIND_MOUSE,            /* HID appearance: mouse */
    TD_BT_KIND_GAMEPAD           /* HID appearance: joystick or gamepad */
} td_bt_kind_t;

    /* One device the last scan found. */
typedef struct
{
    uint8_t addr[TD_BT_ADDR_LEN];
    uint8_t addr_type;
    int8_t rssi;                 /* dBm, the strongest heard */
    td_bt_kind_t kind;
    char name[TD_BT_NAME_LEN];
    bool classic;                /* Bluetooth Classic (BR/EDR), not LE */
} td_bt_device_t;

    /* One slot's stored pairing. */
typedef struct
{
    int slot;
    uint8_t addr[TD_BT_ADDR_LEN];
    char name[TD_BT_NAME_LEN];
    bool connected;              /* delivering input now */
    bool reconnects;
} td_bt_paired_t;

typedef struct
{
    void (*status)(td_bt_status_t *out);
      /* Listen for a while and collect devices; false (the reason in
     * status().message) when refused, for example too little memory. */
    bool (*scan)(void);
      /* The last scan's devices, strongest first; -1 while a scan runs. */
    int (*scan_results)(td_bt_device_t *out, int max);
      /* Connect dev and keep it in slot, replacing that slot's pairing. */
    bool (*pair)(int slot, const td_bt_device_t *dev);
      /* Let go of a slot's device and stop reconnecting it; the pairing stays. */
    bool (*disconnect)(int slot);
      /* The stored pairings, one per slot that has one; -1: not known yet. */
    int (*paired)(td_bt_paired_t *out, int max);
    bool (*forget)(int slot);
      /* Whether a slot's device reconnects by itself (on: also now). */
    bool (*set_reconnect)(int slot, bool on);
} td_bt_ops_t;

    /* ------------------------------------------------------ software update */

enum
{
    TD_OTA_IDLE,
    TD_OTA_CHECKING,
    TD_OTA_INSTALLING,
    TD_OTA_DONE,
    TD_OTA_FAILED
};

typedef struct
{
    char version[32];          /* running firmware, e.g. "0.1.0" */
    char built[32];            /* "Sep 24 2026 10:12:03" */
    char sdk[32];              /* "v5.3.1" */
    char running[17];          /* slot names, e.g. "ota_0" */
    char next[17];             /* where an update goes */
    bool on_trial;             /* new version not confirmed yet: a crash rolls back */
    bool can_roll_back;        /* the other slot holds a working version */
    char other_version[32];    /* its version */
} td_ota_info_t;

typedef struct
{
    int state;                 /* TD_OTA_* */
    int percent;               /* -1 while the size is unknown */
    uint32_t done, total;      /* bytes */
    uint32_t bytes_per_s;
    char new_version[32];      /* of the image being checked / installed */
    char new_built[32];
    char message[96];
} td_ota_status_t;

    /* The newest official release, as the port's update feed describes it. */
typedef struct
{
    bool valid;                /* a check succeeded */
    bool newer;                /* and it is newer than the installed version */
    char version[24];
    char date[12];             /* "2026-10-02" */
    char url[200];             /* its app image: give it to start() */
    uint32_t size;             /* bytes, 0 unknown */
    char notes[128];           /* the release page */
    char error[96];            /* why the last check failed, "" when it did not */
    uint32_t checks;           /* finished checks so far (to see a new result) */
} td_ota_release_t;

    /* Firmware updates (optional). Sources are an http(s):// URL or a real
 * file path; the work happens in the background. */
typedef struct
{
    void (*info)(td_ota_info_t *out);
    bool (*start)(const char *source, bool check_only);
    void (*status)(td_ota_status_t *out);
    void (*cancel)(void);
    void (*restart)(void);
    bool (*roll_back)(void);   /* boot the other slot's version */

        /* Official releases (optional, NULL: none). check_official looks up the
     * newest one in the background; quiet keeps status() as it is (a check
     * of its own, not one the user asked for). The result: official(). */
    bool (*check_official)(bool quiet);
    void (*official)(td_ota_release_t *out);
      /* "Check daily and notify me", kept by the port (default on). */
    bool (*auto_check)(void);
    void (*set_auto_check)(bool on);
      /* The version the user was last told about, so each is told once. */
    void (*notified)(char *out, int cap);
    void (*set_notified)(const char *version);

        /* Board settings (pins) that only the running firmware has, built in
     * from its board.conf (optional, NULL: none). Firmware built without
     * them, such as an official release, would start without them, so
     * Software Update offers to save them before it installs.
     * unsaved_settings counts them; save_settings writes them to the device
     * (false on failure) and describes the outcome in msg. */
    int (*unsaved_settings)(void);
    bool (*save_settings)(char *msg, int cap);
} td_ota_ops_t;

    /* ------------------------------------------------------------ downloads */

enum
{
    TD_FETCH_IDLE,
    TD_FETCH_RUNNING,
    TD_FETCH_DONE,
    TD_FETCH_FAILED
};

typedef struct
{
    int state;                 /* TD_FETCH_* */
    uint32_t done, total;      /* bytes; total 0 while unknown */
    char message[96];          /* why it failed */
} td_fetch_status_t;

    /* Downloads (optional; the Store uses them). start() copies source, an
 * http(s):// URL or a real file path (also file://), into the real file
 * path dest, replacing it, in the background; one at a time. HTTPS is
 * checked against the port's trusted certificates and redirects are
 * followed. A download larger than max bytes (0: no limit) fails. A failed
 * or cancelled download removes dest. */
typedef struct
{
    bool (*start)(const char *source, const char *dest, uint32_t max);
    void (*status)(td_fetch_status_t *out);
    void (*cancel)(void);
} td_fetch_ops_t;

    /* One system task (thread), for the Task Manager. */
typedef struct
{
    char name[16];
    char state;                /* 'R' running, 'r' ready, 'B' blocked, 'S' suspended, 'D' deleted */
    uint8_t priority;
    int8_t core;               /* pinned to this core, -1 any */
    uint32_t stack_free;       /* bytes never used; UINT32_MAX if not sampled */
    int16_t cpu_tenths;        /* share of all cores since the previous call, in 0.1 %; -1 unknown */
} td_task_info_t;

    /* A file a port puts on every new Desktop (td_sysinfo_t.desktop_files). */
typedef struct
{
    const char *name;          /* "Credits.txt"; NULL ends the list */
    const char *text;          /* the file's contents */
} td_desktop_file_t;

#define TD_USER_ROLE_USER  0
#define TD_USER_ROLE_ADMIN 1
#define TD_USER_ROLE_ROOT  2
#define TD_RIGHT_USERS     (1u << 0)
#define TD_RIGHT_SYSTEM    (1u << 1)
#define TD_RIGHT_NETWORK   (1u << 2)
#define TD_RIGHT_HARDWARE  (1u << 3)
#define TD_RIGHT_SHARED    (1u << 4)
#define TD_RIGHT_TIME      (1u << 5)
#define TD_RIGHT_APPS      (1u << 6)
#define TD_RIGHT_ALL       127u
typedef struct
{
    char name[32];
    int role;
    uint32_t rights;
} td_user_info_t;
typedef struct
{
    int (*list)(int index, td_user_info_t *out);
    int (*role)(const char *username);
    uint32_t (*rights)(const char *username);
    uint32_t (*generation)(const char *username);
    int (*create)(const char *actor, const char *name, const char *password, int role, uint32_t rights);
    int (*access_set)(const char *actor, const char *name, int role, uint32_t rights);
    int (*password_set)(const char *actor, const char *name, const char *old_password, const char *password);
    uint32_t (*remembered)(char *name, int cap);
    bool (*remember_allowed)(const char *name);
    uint32_t (*login)(const char *name, const char *password);
    int (*boot_user_set)(const char *actor, const char *name);
    int (*require_password)(const char *actor);
      /* Optional password hints, shown at Sign in to anyone at the device:
     * get fills out ("" none); set is allowed for the account itself and
     * whoever may manage it, "" removes it. 0 or a negative errno. */
    int (*hint_get)(const char *name, char *out, int cap);
    int (*hint_set)(const char *actor, const char *name, const char *hint);
} td_user_ops_t;
#define TD_HINT_MAX 64   /* bytes, with the ending 0 */
typedef struct
{
    const char *platform;     /* "ESP32-C6", "Windows host", ... */
    const char *chip;          /* e.g. "ESP32-C6 rev 0.1, 1 core" */
    const char *sdk_version;   /* e.g. ESP-IDF version */

        /* Heap in bytes. With external RAM (psram_total non-zero) these cover
     * the internal RAM only: it is the scarce part (task stacks, DMA, the
     * SSH server's start check), and the two are shown separately. */
    uint32_t (*free_heap)(void);
    uint32_t (*min_free_heap)(void);
    uint32_t (*total_heap)(void);
      /* External RAM (PSRAM) on the heap (optional; 0 or NULL: none). */
    uint32_t (*psram_free)(void);
    uint32_t (*psram_total)(void);
    int (*task_count)(void);
    int (*cpu_mhz)(void);
      /* Optional: the chip's own temperature (its die, not the room) in
     * tenths of a degree Celsius; false when it cannot be read. */
    bool (*chip_temp)(int *tenths_c);
      /* Optional: fill up to max tasks, return how many, or -1 when they
     * cannot be listed now (out of memory). CPU shares are measured between
     * calls (the first call has none). Tasks whose name starts with "IDLE"
     * are the idle time. */
    int (*tasks)(td_task_info_t *out, int max);

        /* The system clock (optional): seconds since 1970-01-01 UTC; false
     * while the clock is not set. */
    bool (*time_now)(int64_t *utc);
      /* Set the system clock (optional; the Date & time window allows it for
     * root only). */
    bool (*time_set)(int64_t utc);
      /* Automatic time from the network (optional): on/off (kept across
     * reboots) and "sync now", which works in the background. */
    bool (*time_auto_get)(void);
    bool (*time_auto_set)(bool on);
    bool (*time_sync)(void);

        /* The current desktop user's time zone as an offset from UTC in seconds
     * (optional). */
    bool (*get_tz)(long *seconds);
    bool (*set_tz)(long seconds);

    const td_net_ops_t *net;
    const td_display_ops_t *displays;   /* Settings -> Displays (optional) */
    const td_ota_ops_t *ota;   /* NULL: no updates on this platform */
      /* Downloads (optional, NULL: none) and the Store's catalog, an
     * http(s):// URL or a real file path of a catalog.txt (optional, NULL:
     * the official one). */
    const td_fetch_ops_t *fetch;
    const char *store_url;
      /* With ota NULL (optional): why, and how to update instead; lines
     * separated by '\n'. Software Update shows it. */
    const char *no_ota_text;

        /* User accounts (optional; without them the desktop is root's). */
    bool (*user_exists)(const char *user);
    bool (*authenticate)(const char *user, const char *password);
    const td_user_ops_t *users;

        /* Persist the Settings app blob (NVS on ESP32, a file on the host). */
    bool (*settings_load)(void *data, int len);
    bool (*settings_save)(const void *data, int len);

    const td_fs_ops_t *fs;

        /* Optional extra "About" line, e.g. the embedded shell version. */
    const char *extra;

        /* Optional files written next to Welcome.txt when a user's Desktop
     * folder is first created, e.g. a port's Credits.txt. An array ended by
     * an entry with name NULL; names are plain file names (no '/' or '\'),
     * others are skipped. */
    const td_desktop_file_t *desktop_files;

        /* Optional: a mouse and a keyboard the board reads itself (USB on the
     * ESP32-S3), for the Mouse and Keyboard apps. NULL: none, and no app. */
    const td_mouse_ops_t *mouse;
    const td_keyboard_ops_t *keyboard;

        /* Optional: kiosk mode. A Python script (a shell path, such as
     * "/root/hmi.py") the desktop runs full screen at start, with no
     * taskbar, Start menu or desktop (apps/kiosk.c). NULL or "": off. */
    const char *kiosk_app;
      /* Optional startup artwork; app-independent and never compiled into firmware. */
    const char *kiosk_splash;
    bool kiosk_hide_status;

        /* Optional: Bluetooth keyboards and mice (the Bluetooth app, the bt
     * command). NULL: none on this port or build. */
    const td_bt_ops_t *bt;

        /* Optional: drives besides the board's own file system, such as an SD
     * card, while they are there: the desktop shows an icon for each, and
     * Files opens them. drives() fills up to max and returns how many (it
     * is called every few seconds; keep it cheap). drive_eject (optional)
     * lets one go so it can be taken out; false with *why when it cannot. */
    int (*drives)(td_drive_t *out, int max);
    bool (*drive_eject)(const char *path, const char **why);

        /* Optional: batteries, for System Monitor. batteries() fills up to max
     * and returns how many there are; it is called every tick, so keep it to
     * registers the port already has cached rather than a bus round trip per
     * field. A board with no fuel gauge leaves it NULL and the app says so. */
    int (*batteries)(td_battery_t *out, int max);

        /* Optional: a GNSS receiver (the GPS app). NULL on a board with none or
     * a build without one, and the app then says so rather than showing an
     * empty window. See td_gps_ops_t above for why start/stop are a pair. */
    const td_gps_ops_t *gps;

        /* Optional: an inertial sensor for the IMU app. NULL on a board with
     * none, and the app is not registered then. */
    const td_imu_ops_t *imu;

        /* Optional: what a BEL means on this board -- a beep, a flash, nothing.
     * Called when a terminal application receives a BEL in ordinary text, from
     * any app that writes through a td_vterm: Terminal, Editor's output pane.
     * NULL on a board with no way to make a noise, and the BEL is then simply
     * ignored, which is what every terminal does when it has no bell. */
    void (*bell)(void);

        /* Optional: the USB-C port's role and host-mode devices (the USB page in
     * Settings). NULL on a board without a switchable port; see td_usb_ops_t. */
    const td_usb_ops_t *usb;

        /* Optional: the colours the board paints its own on-glass controls in
     * (this port's margin columns and bottom strip). NULL: the board has no
     * such controls, and Settings shows no control for them.
     *
     * THE COLOURS ARE THE BOARD'S, NOT THE DESKTOP'S, which is why this is an
     * ops hook rather than a field on td_theme_t: the margins are drawn by the
     * port's painter straight to the panel in RGB565, outside the desktop's
     * 256-colour index space, so a theme cannot describe them and a board with no
     * margins must not be offered a setting for them.
     *
     * IT IS THE LAST MEMBER FOR A REASON. Appending keeps every existing offset
     * where it was, so a translation unit compiled against an older header still
     * agrees with the library about where `imu`, `usb` and the rest live. Adding
     * a field in the middle silently shifts everything after it, and the symptom
     * is not a crash -- it is a member reading as NULL, which looks like a port
     * forgetting to fill it in. */
    const td_margin_ops_t *margin;
} td_sysinfo_t;

    /* Install / read the port's sysinfo (never NULL; unset members are NULL). */
void td_set_sysinfo(const td_sysinfo_t *info);
const td_sysinfo_t *td_sysinfo(void);

#endif /* TD_SYSINFO_H */
