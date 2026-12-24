#ifndef FW_H
#define FW_H
#include "kstd.h"

/* Kernel packet filter.  Rules are consulted for every IPv4 packet that
   enters handle_ip() or leaves ip_send_ex(); the first matching rule wins,
   otherwise the direction's default policy decides.  ARP is not filtered. */
#define FW_RULES   16

#define FW_DIR_IN  0
#define FW_DIR_OUT 1

#define FW_DENY    0
#define FW_ALLOW   1

typedef struct {
    uint8_t  used;
    uint8_t  action;    /* FW_ALLOW / FW_DENY                           */
    uint8_t  proto;     /* 0 any, 1 icmp, 6 tcp, 17 udp                 */
    uint16_t port;      /* 0 any, else destination port (1..65535)      */
    uint32_t hits;      /* packets matched since boot                   */
} fw_rule_t;

typedef struct {
    int      enabled;
    int      def_in, def_out;       /* FW_ALLOW / FW_DENY   */
    uint32_t in_pass, in_drop;
    uint32_t out_pass, out_drop;
    int      nrules;                /* used slots            */
} fw_stats_t;

void        fw_init(void);
int         fw_allow(int dir, uint8_t proto, uint16_t port);
int         fw_is_enabled(void);
const char *fw_proto_name(uint8_t proto);
void        fw_stats(fw_stats_t *st);
int         fw_rule_get(int slot, fw_rule_t *out);
int         fw_add(int action, uint8_t proto, uint16_t port);
int         fw_del(int slot);
void        fw_flush(void);
void        fw_set_default(int dir, int allow);
void        fw_set_enabled(int on);
void        fw_load(void);
void        fw_save(void);
int         fw_selftest(void);

#endif