/*
 * QRTR as the QMI helpers (sys/board/qmi.h) need it: datagrams to and from a port of a node of
 * Qualcomm's IPC router, and the question "where is that service".
 *
 * On the phone the router's other nodes are the processors beside ours (the Wi-Fi DSP is one), and
 * the datagrams travel over GLINK; whoever implements that hands these four calls to the QMI
 * helpers with hakios_qmi_set_transport(). On a development machine a test puts a fake in the
 * same place. Nothing here knows what is inside a datagram.
 */
#ifndef _SYS_HAKIOS_QRTR_H_
#define _SYS_HAKIOS_QRTR_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct hakios_qrtr_port;

/*
 * A datagram for the port has arrived from (node, port). The data is the caller's again on return.
 */
typedef void (*hakios_qrtr_receive_t)(void *context, uint32_t node, uint32_t port, const void *data, size_t length);
/*
 * A server of a service that was asked for with lookup() has appeared at (node, port), or the one
 * that was there has gone. Called once for each that exists when the question is asked, too.
 */
typedef void (*hakios_qrtr_server_t)(void *context, bool arrived, uint32_t service, uint32_t version, uint32_t instance,
    uint32_t node, uint32_t port);

/*
 * Both callbacks come from one thread at a time, never from interrupt context, and may sleep
 * (the QMI helpers take a mutex in them and call their user's handlers from them). `context` is
 * what open() was given.
 */
struct hakios_qrtr_ops {
	/* A port of our own node; NULL if there is none to be had. */
	struct hakios_qrtr_port *(*open)(hakios_qrtr_receive_t receive, hakios_qrtr_server_t server, void *context);
	/* One datagram to (node, port); 0, or an errno. May sleep. Up to 8192 bytes. */
	int (*send)(struct hakios_qrtr_port *port, uint32_t node, uint32_t to_port, const void *data, size_t length);
	/* Tell this port's `server` callback about the servers of that service, now and from now on; 0, or an errno. */
	int (*lookup)(struct hakios_qrtr_port *port, uint32_t service, uint32_t version, uint32_t instance);
	/* No callback comes after this has returned. */
	void (*close)(struct hakios_qrtr_port *port);
};

/* The transport there is; NULL takes it away (handles made before keep the one they were made with). */
void hakios_qmi_set_transport(const struct hakios_qrtr_ops *ops);

/*
 * Cross-DSP QRTR bridge (AP node 1 forwarding between MPSS node 0 and ADSP node 5):
 * Matches Linux net/qrtr/af_qrtr.c + net/qrtr/ns.c so MPSS and ADSP discover each other's
 * QMI services (notably SERVREG_NOTIF 66:74 <-> 66:180 for avs/audio PDR) and exchange
 * cross-node DATA / RESUME_TX datagrams through AP.
 */
#define HAKIOS_QRTR_NODE_MPSS   0u
#define HAKIOS_QRTR_NODE_AP     1u
#define HAKIOS_QRTR_NODE_ADSP   5u

struct hakios_qrtr_bridge_pkt {
	uint32_t type;
	uint32_t from_node, from_port;
	uint32_t confirm;
	uint32_t to_node, to_port;
	uint32_t size;
};

int hakios_adsp_qrtr_forward(const struct hakios_qrtr_bridge_pkt *hdr, const void *data);
int hakios_mpss_qrtr_forward(const struct hakios_qrtr_bridge_pkt *hdr, const void *data);
unsigned hakios_adsp_qrtr_replay_servers(uint32_t to_node);
unsigned hakios_mpss_qrtr_replay_servers(uint32_t to_node);
unsigned hakios_adsp_qrtr_lookup_servers(uint32_t to_node, uint32_t service, uint32_t instance);
unsigned hakios_mpss_qrtr_lookup_servers(uint32_t to_node, uint32_t service, uint32_t instance);
void hakios_adsp_qrtr_bridge_stats(const char *tag);
void hakios_mpss_qrtr_bridge_stats(const char *tag);
void hakios_adsp_smem_cross_dsp_telemetry(const char *tag);

#endif /* _SYS_HAKIOS_QRTR_H_ */
