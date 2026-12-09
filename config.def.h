/* See LICENSE file for copyright and license details. */

/* path to dwmbar fifo */
static const char fifo_path[] = "/tmp/dwmbar.fifo";

/* maximum length of a single block in bytes */
#define BLOCK_OUTPUT_LEN 200

/* delimiter for blocks
 * set to NULL to don't show delimiter
 * (WARN: don't set to non-printable character) */
static const char delimiter = '|';

/* should there be spaces around delimiter [0/1]
 * works only when delimiter enabled */
static const int with_spaces = 1;

/* placeholder for block which doesn't output anything */
static const char empty_block[] = "...";

/* setup your blocks here */
/* TODO: implement using commands directly (without script),
   e.g. `xkb-switch` or `date '+%R %d/%m/%Y %a'` */
static const Block blocks[] = {
    /* name */      /* command */       /* interval */
    { "player",     "player.sh",        5   },
    { "volume",     "pamixer-volume.sh",5   },
    { "mic",        "pamixer-mic.sh",   5   },
    { "cpu",        "cpu-bars.sh",      1   },
    { "ram",        "ram.sh",           5   },
    { "network",    "network.sh",       5   },
    { "temperature","temperature.sh",   5   },
    { "keyboard",   "xkb-switch.sh",    3   },
    { "datetime",   "datetime.sh",      60  },
};

/* long running services to listen for their output */
/* define USE_SERVICES to compile with services */
#define USE_SERVICES
static const Service services[] = {
    /* block */     /* command */           /* filter */
    { "keyboard",   "xkb-switch -W",        NULL            },
 /* { "volume",     "acpi_listen",          "button/"       }, */
    { "volume",     "pactl subscribe",      " on client #"  },
    { "player",     "playerctl -F status",  NULL            },
    { "player",     "playerctl -F metadata -f '{{ xesam:title }}'", NULL },
 /* { "player",     "mpc idle",             "player"        }, */
};
