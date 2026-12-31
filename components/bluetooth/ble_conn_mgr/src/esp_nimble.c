/*
 * SPDX-FileCopyrightText: 2019-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <inttypes.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_event.h"
#include "esp_timer.h"
#include "nvs.h"
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 0)
#include "esp_mac.h"
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"

#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_uuid.h"
#include "host/ble_att.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_hs_adv.h"
#include "host/ble_sm.h"
#include "host/ble_l2cap.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "nimble/hci_common.h"

/*
 * When CONFIG_BT_NIMBLE_EXT_ADV is enabled (BLE 5 capable targets), ble_conn_mgr uses NimBLE extended GAP
 * (ble_gap_ext_disc, ble_gap_ext_connect, ble_gap_ext_adv_*). When it is disabled (e.g. ESP32 + NimBLE),
 * legacy 4.x GAP APIs are used so the component still builds and runs.
 */
#if defined(CONFIG_BT_NIMBLE_EXT_ADV) && CONFIG_BT_NIMBLE_EXT_ADV
#define BLE_CONN_MGR_NIMBLE_USE_EXT_GAP 1
#else
#define BLE_CONN_MGR_NIMBLE_USE_EXT_GAP 0
#endif

#if MYNEWT_VAL(BLE_SM_SC) || defined(CONFIG_BLE_CONN_MGR_ROLE_CENTRAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
#include "ble_hs_priv.h"
#endif
#if MYNEWT_VAL(BLE_SM_SC)
#include "ble_sm_priv.h"
#endif
#include "os/os_mempool.h"
#include "os/os_mbuf.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#if ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(5, 0, 0)
#include "esp_nimble_hci.h"
#endif

#include "esp_ble_conn_mgr.h"
#include "esp_nimble.h"

#if BLE_CONN_MGR_NIMBLE_USE_EXT_GAP
#include "nimble/ble.h"
#endif

/* Resolved AUTO_SID for code paths; sdkconfig may predate Kconfig symbol (treat as default 2). */
#if CONFIG_BLE_CONN_MGR_PERIODIC_SYNC
#ifdef CONFIG_BLE_CONN_MGR_PERIODIC_SYNC_AUTO_SID
#define BLE_CONN_MGR_EXT_PSI_AUTO_SID (CONFIG_BLE_CONN_MGR_PERIODIC_SYNC_AUTO_SID)
#else
#define BLE_CONN_MGR_EXT_PSI_AUTO_SID (2)
#endif
#else
#define BLE_CONN_MGR_EXT_PSI_AUTO_SID (-1)
#endif

/* NimBLE GAP callbacks use limited stack. Post compact event payload structs instead of the full union type.
 * These typedefs match the corresponding union members at offset 0 for esp_event_post payloads. */
typedef struct {
    uint16_t conn_handle;
    int status;
    esp_ble_conn_params_t params;
} blecm_evt_conn_param_update_t;

typedef struct {
    uint16_t conn_handle;
    int status;
    bool encrypted;
    bool authenticated;
    uint8_t peer_addr[6];
    uint8_t peer_addr_type;
} blecm_evt_enc_change_t;

typedef struct {
    uint16_t conn_handle;
    esp_ble_conn_sm_action_t action;
    uint32_t passkey;
} blecm_evt_passkey_action_t;

typedef struct {
    uint16_t conn_handle;
    uint8_t peer_addr[6];
    uint8_t peer_addr_type;
    uint32_t attempt_id;
} blecm_evt_connected_t;

typedef struct {
    int status;
    uint8_t peer_addr[6];
    uint8_t peer_addr_type;
    uint32_t attempt_id;
} blecm_evt_connect_failed_t;

typedef struct {
    uint16_t conn_handle;
} blecm_evt_disc_complete_t;

typedef struct {
    uint16_t conn_handle;
    uint16_t reason;
    uint8_t peer_addr[6];
    uint8_t peer_addr_type;
} blecm_evt_disconnected_t;

typedef struct {
    uint16_t conn_handle;
    uint16_t channel_id;
    uint16_t mtu;
} blecm_evt_mtu_update_t;

_Static_assert(sizeof(blecm_evt_conn_param_update_t) == sizeof(((esp_ble_conn_event_data_t *)0)->conn_param_update),
               "conn_param_update event layout");
_Static_assert(sizeof(blecm_evt_enc_change_t) == sizeof(((esp_ble_conn_event_data_t *)0)->enc_change),
               "enc_change event layout");
_Static_assert(sizeof(blecm_evt_passkey_action_t) == sizeof(((esp_ble_conn_event_data_t *)0)->passkey_action),
               "passkey_action event layout");
_Static_assert(sizeof(blecm_evt_connected_t) == sizeof(((esp_ble_conn_event_data_t *)0)->connected),
               "connected event layout");
_Static_assert(sizeof(blecm_evt_connect_failed_t) == sizeof(((esp_ble_conn_event_data_t *)0)->connect_failed),
               "connect_failed event layout");
_Static_assert(sizeof(blecm_evt_disc_complete_t) == sizeof(((esp_ble_conn_event_data_t *)0)->disc_complete),
               "disc_complete event layout");
_Static_assert(sizeof(blecm_evt_disconnected_t) == sizeof(((esp_ble_conn_event_data_t *)0)->disconnected),
               "disconnected event layout");
_Static_assert(sizeof(blecm_evt_mtu_update_t) == sizeof(((esp_ble_conn_event_data_t *)0)->mtu_update),
               "mtu_update event layout");

static const char *TAG = "blecm_nimble";

/* Apps may disallow new pairing; default allowed. */
static bool s_pairing_allowed = true;
#if NIMBLE_BLE_SM
/* When pairing is disallowed, set sm_sec_lvl to 1 so NimBLE rejects Pairing Request. */
static uint8_t s_saved_sm_sec_lvl;
static bool s_sm_sec_lvl_overridden;
#endif
#if defined(CONFIG_BLE_CONN_MGR_GATT_CHANGED_AUTO) && defined(CONFIG_BT_NIMBLE_GATT_CACHING) && \
    (defined(CONFIG_BLE_CONN_MGR_ROLE_PERIPHERAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH))
static const char *NVS_NS_BLE_CONN_MGR = "ble_conn_mgr";
static const char *NVS_KEY_GATT_SCHEMA_VER = "gatt_schema_ver";
/* Schema version to persist after at least one Service Changed indication is acked (BLE_HS_EDONE). */
static uint32_t s_gatt_schema_nvs_pending_ver;
static void esp_ble_conn_gatt_schema_commit_nvs(uint32_t ver);
#endif

/* BLE disconnect reason sentinel value: indicates no disconnect has occurred yet */
#define BLE_CONN_DISCONNECT_REASON_INVALID 0xFFFF
/* Owner key for attribute values held by the local GATT server. Independent of
 * L2CAP CoC: GATT register / access / notify always need this, including
 * peripheral-only examples that leave BLE_L2CAP_COC_MAX_NUM at 0. Remote
 * (client) reads are cached under their own connection handle: an ATT handle
 * is only unique within one GATT database, and the local server's handles
 * overlap with every peer's. */
#define BLE_CONN_ATTR_LOCAL_CONN BLE_CONN_HANDLE_INVALID

#if MYNEWT_VAL(BLE_L2CAP_COC_MAX_NUM) >= 1
#define L2CAP_COC_MTU CONFIG_BLE_CONN_MGR_L2CAP_COC_MTU
#define L2CAP_COC_BUF_COUNT (20 * MYNEWT_VAL(BLE_L2CAP_COC_MAX_NUM))
/* L2CAP CoC MTU range:
 * - Minimum: 23 bytes (mandated by Bluetooth Core Specification Vol 3, Part A, Section 5.1 for LE Credit Based Flow Control Mode)
 * - Maximum: Use configured L2CAP_COC_MTU value (typically 512 bytes in practical implementations)
 */
#define L2CAP_COC_MTU_MIN 23
#define L2CAP_COC_MTU_MAX L2CAP_COC_MTU
/* BLE L2CAP CoC PSM range for LE: 0x0001 - 0x00FF
 * Per Bluetooth Core Specification Vol 3, Part A, Section 4.2.22 (SPSM for LE Credit Based Flow Control)
 * - 0x0001 - 0x007F: Fixed Bluetooth SIG-defined services
 * - 0x0080 - 0x00FF: Dynamic custom services
 */
#define L2CAP_COC_PSM_MIN 0x0001
#define L2CAP_COC_PSM_MAX 0x00FF
/* BLE L2CAP SDU size range: 23 - 65535 bytes
 * Per Bluetooth Core Specification, maximum SDU size is 64KB (65535 bytes)
 * Minimum is aligned with L2CAP_COC_MTU_MIN (23 bytes)
 * Note: Maximum is naturally limited by uint16_t type (65535), so no upper bound check needed
 */
#define L2CAP_COC_SDU_SIZE_MIN L2CAP_COC_MTU_MIN
#define L2CAP_COC_SDU_SIZE_MAX 65535

static bool s_l2cap_coc_mem_inited = false;
static SemaphoreHandle_t s_l2cap_coc_mem_lock = NULL;
static StaticSemaphore_t s_l2cap_coc_mem_lock_buf;
static portMUX_TYPE s_l2cap_coc_mem_lock_mux = portMUX_INITIALIZER_UNLOCKED;
#define L2CAP_COC_MEM_LOCK_TIMEOUT_MS 2000
static struct os_mempool s_l2cap_coc_mbuf_mempool;
static struct os_mbuf_pool s_l2cap_coc_os_mbuf_pool;
static os_membuf_t s_l2cap_coc_mem[OS_MEMPOOL_SIZE(L2CAP_COC_BUF_COUNT, L2CAP_COC_MTU)];
#endif

/* Event source task related definitions */
ESP_EVENT_DEFINE_BASE(BLE_CONN_MGR_EVENTS);

#if BLE_CONN_MGR_NIMBLE_USE_EXT_GAP && CONFIG_BLE_CONN_MGR_PERIODIC_SYNC && (BLE_CONN_MGR_EXT_PSI_AUTO_SID >= 0)
/* NimBLE rejects ble_gap_periodic_adv_sync_create while BLE_GAP_OP_SYNC is already in flight (EBUSY). */
static bool s_periodic_sync_create_pending;
#endif

#if defined(CONFIG_BLE_CONN_MGR_ROLE_CENTRAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
/**
 * @brief   This structure maps handler which are used to BLE descriptor characteristics.
 */
typedef struct dsc_uuid_t {
    SLIST_ENTRY(dsc_uuid_t) next;
    struct ble_gatt_dsc dsc;
} dsc_uuid_t;
SLIST_HEAD(dsc_uuid_list, dsc_uuid_t);

/**
 * @brief   This structure maps handler which are used to BLE characteristics.
 */
typedef struct chr_uuid_t {
    SLIST_ENTRY(chr_uuid_t) next;
    struct ble_gatt_chr chr;

    struct dsc_uuid_list dscs;
} chr_uuid_t;
SLIST_HEAD(chr_uuid_list, chr_uuid_t);
#endif

/**
 * @brief   This structure maps handler required by UUID which are used to BLE services.
 */
typedef struct svc_uuid_t {
    SLIST_ENTRY(svc_uuid_t) next;
    uint16_t conn_handle;                                 /* Peer owner; BLE_CONN_HANDLE_INVALID for local services */
#if defined(CONFIG_BLE_CONN_MGR_ROLE_CENTRAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
    struct ble_gatt_svc gatt_svc;

    struct chr_uuid_list chrs;
#endif
    esp_ble_conn_svc_t svc;
    uint16_t *chr_handles;                              /* Characteristic value handles filled after GATT register */
} svc_uuid_t;
SLIST_HEAD(svc_uuid_list_t, svc_uuid_t);

/**
 * @brief   This structure maps handler required by UUID which are used to read or write.
 */
typedef struct attr_mbuf_t {
    SLIST_ENTRY(attr_mbuf_t) next;
    uint16_t conn_handle;                               /* Owning link, or BLE_CONN_ATTR_LOCAL_CONN for the local GATT server */
    uint8_t *outbuf;                                    /* Data buffer as read or write for characteristics */
    uint16_t outlen;                                    /* Data length as read or write for characteristics */
    uint16_t attr_handle;                               /* Executed handle when characteristic is read or written */
    uint8_t type;                                       /* Type of the UUID */
    esp_ble_conn_uuid_t uuid;                           /* Universal UUID, to be used for any-UUID static allocation */
} attr_mbuf_t;
SLIST_HEAD(attr_mbuf_list, attr_mbuf_t);

/**
 * @brief   This structure maps handler required by event which are used to .
 */
typedef struct {
    esp_ble_conn_event_t event;
    uint16_t data_len;
    void *data;
    void *handle;
} esp_ble_conn_event_ctx_t;

typedef struct esp_ble_conn_pending_t {
    SLIST_ENTRY(esp_ble_conn_pending_t) next;
    uint8_t peer_addr[6];
    uint8_t peer_addr_type;
    uint32_t attempt_id;
    int64_t start_us;
} esp_ble_conn_pending_t;
SLIST_HEAD(esp_ble_conn_pending_list_t, esp_ble_conn_pending_t);

typedef struct esp_ble_conn_link_t {
    SLIST_ENTRY(esp_ble_conn_link_t) next;
    uint16_t conn_handle;
    uint16_t disconnect_reason;
    uint8_t peer_addr[6];
    uint8_t peer_addr_type;
    uint16_t refcount;
    bool removed;
    SemaphoreHandle_t semaphore;
    SemaphoreHandle_t op_mutex;                    /* Serializes GATT procedures that wait on `semaphore` */
    QueueHandle_t queue;
    esp_err_t last_read_rc;
    esp_err_t last_notify_rc;
    esp_err_t last_write_rc;
#if MYNEWT_VAL(BLE_SM_SC)
    struct ble_sm_sc_oob_data sc_oob_local_store;   /* Per-link local SC OOB backing storage */
    struct ble_sm_sc_oob_data sc_oob_remote_store;  /* Per-link peer SC OOB backing storage */
#endif
} esp_ble_conn_link_t;
SLIST_HEAD(esp_ble_conn_link_list_t, esp_ble_conn_link_t);

typedef struct {
    esp_ble_conn_scan_cb_t scan_cb;
    void *scan_cb_arg;
    SemaphoreHandle_t list_lock;
#if defined(CONFIG_BLE_CONN_MGR_ROLE_CENTRAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
    SemaphoreHandle_t connect_lock; /* Serializes GAP submissions with ID-scoped cancellation. */
#endif
    struct esp_ble_conn_link_list_t link_list;
    struct esp_ble_conn_pending_list_t pending_list;
} esp_ble_conn_mgr_ctx_t;

#if MYNEWT_VAL(BLE_L2CAP_COC_MAX_NUM) >= 1
typedef struct esp_ble_conn_l2cap_coc_cb_ctx_t {
    SLIST_ENTRY(esp_ble_conn_l2cap_coc_cb_ctx_t) next;
    esp_ble_conn_l2cap_coc_event_cb_t cb;
    void *cb_arg;
    uint16_t psm;
    bool auto_free; /* true: free on connect failure/disconnect; false: persistent server ctx */
} esp_ble_conn_l2cap_coc_cb_ctx_t;
SLIST_HEAD(esp_ble_conn_l2cap_coc_cb_ctx_list, esp_ble_conn_l2cap_coc_cb_ctx_t);
#endif

/**
 * @brief   This structure maps handler required by session which are used to BLE connection management.
 */
typedef struct esp_ble_conn_session_t {
    uint8_t                    *device_name;           /* Local name for peripheral (broadcast when advertising) */
    uint8_t                    *remote_name;           /* Remote name for central (target to connect when scan_cb is NULL) */
    int32_t                     auto_connect_timeout_ms; /* GAP duration when a scan result triggers a connection */

    uint16_t                    adv_data_len;           /* Advertisement data length, it is also used by extended */
    uint16_t                    adv_rsp_data_len;       /* Scan responses data length, it is also used by extended */

    uint8_t                    *adv_data_buf;           /* Advertisement data buffer, it is also used by extended */
    uint8_t                    *adv_rsp_data_buf;       /* Scan responses data buffer, it is also used by extended */

#if defined(CONFIG_BLE_CONN_MGR_PERIODIC_ADV)
    uint16_t                    per_adv_data_len;       /* Periodic advertisement data length */
    uint8_t                    *per_adv_data_buf;       /* Periodic advertisement data buffer */
#endif
#if defined(CONFIG_BLE_CONN_MGR_PERIODIC_ADV_WITH_RESP)
    esp_ble_conn_pawr_params_t  pawr_params;            /* PAwR / periodic adv parameters (AP) */
    bool                        pawr_params_set;        /* True if pawr_params was configured by app */
#endif

    struct svc_uuid_list_t      uuid_list;              /* List required by UUID which are used to BLE services */
    struct attr_mbuf_list       mbuf_list;              /* List required by UUID which are used to BLE characteristics */
    SemaphoreHandle_t           gatt_lock;              /* Serializes UUID discovery and attribute caches */

    uint8_t                     ext_adv_handle;         /* NimBLE ext-adv set index; must be < BLE_ADV_INSTANCES */
#if defined(CONFIG_BLE_CONN_MGR_PERIODIC_SYNC) || defined(CONFIG_BLE_CONN_MGR_PERIODIC_SYNC_TRANSFER)
    uint16_t                    periodic_sync_handle;   /* Last periodic sync handle from the stack */
    bool                        periodic_sync_active;   /* True while a sync is held (handle 0 is valid) */
#endif
#if defined(CONFIG_BLE_CONN_MGR_PERIODIC_SYNC)
    uint8_t                     secondary_adv_max_skip; /* Secondary advertising maximum skip */
#endif
    uint8_t                     own_addr_type;         /* Figure out address to use while advertising */
    uint8_t                     peer_addr_type;        /* Peer address type */
    uint8_t                     peer_addr[6];          /* Peer address */

#if defined(CONFIG_BLE_CONN_MGR_ROLE_CENTRAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
    uint16_t                    disc_chr_cursor;        /* Discovery state: 0=done, 1=continue to chrs/dscs,
                                                         * else=last chr val_handle for descriptor iteration */
    svc_uuid_t                 *svcs_handle;            /* Handle of the service discovery process */
#endif
    esp_ble_conn_scan_cb_t      scan_cb;                /* Scan callback */
    void                       *scan_cb_arg;            /* Scan callback argument */

    uint8_t                      gatt_db_count;         /* Reserved; not used */
    struct ble_gatt_svc_def     *gatt_db;               /* Descriptor table which consists the services and characteristics */

    QueueHandle_t               queue;

    esp_ble_conn_nimble_cb_t    *disconnect_cb;         /* Client disconnect callback */
    esp_ble_conn_nimble_cb_t    *set_mtu_cb;            /* MTU set callback */

    uint32_t                     local_passkey;         /* Local passkey for SMP DISP; 0 = not set, auto-inject disabled */
    /* User-configured adv/scan params; 0/NULL = use defaults */
    esp_ble_conn_adv_params_t     adv_params_cfg;
    esp_ble_conn_scan_params_t   scan_params_cfg;
    bool                         adv_params_set;
    bool                         scan_params_set;
    bool                         nimble_initialized;
    bool                         adv_data_auto_built;   /* Legacy auto-built adv_data_buf includes Flags + Local Name */
    bool                         adv_rsp_auto_built;    /* Legacy scan rsp includes manufacturer (+ optional name) */
    uint8_t                      broadcast_data[BROADCAST_PARAM_LEN];
    bool                         adv_data_auto_include_uuid;
    esp_ble_conn_uuid_type_t     adv_data_auto_uuid_type;
    uint16_t                     adv_data_auto_uuid16;
    uint8_t                      adv_data_auto_uuid128[BLE_UUID128_VAL_LEN];

#if MYNEWT_VAL(BLE_L2CAP_COC_MAX_NUM) >= 1
    struct esp_ble_conn_l2cap_coc_cb_ctx_list l2cap_coc_cb_list; /* L2CAP CoC callback contexts */
#endif
    esp_ble_conn_mgr_ctx_t       mgr_ctx;                /* Manager runtime context (links, pending ops, scan callback, lock) */
} esp_ble_conn_session_t;

#if BLE_CONN_MGR_NIMBLE_USE_EXT_GAP
static esp_err_t esp_ble_conn_ext_adv_handle_assign(esp_ble_conn_session_t *conn_session, uint8_t adv_handle_req)
{
    if (adv_handle_req >= BLE_ADV_INSTANCES) {
        ESP_LOGE(TAG, "adv_handle %u is out of range (NimBLE BLE_ADV_INSTANCES=%u)",
                 (unsigned)adv_handle_req, (unsigned)BLE_ADV_INSTANCES);
        return ESP_ERR_INVALID_ARG;
    }
    conn_session->ext_adv_handle = adv_handle_req;
    return ESP_OK;
}
#endif

static esp_ble_conn_session_t *s_conn_session = NULL;
static esp_ble_conn_mgr_ctx_t s_mgr_ctx_fallback;
static esp_ble_conn_mgr_ctx_t *s_mgr_ctx_ptr = &s_mgr_ctx_fallback;
#define s_mgr_ctx (*s_mgr_ctx_ptr)
#if MYNEWT_VAL(BLE_SM_SC)
_Static_assert(sizeof(esp_ble_conn_sc_oob_data_t) == sizeof(struct ble_sm_sc_oob_data),
               "esp_ble_conn_sc_oob_data_t must match ble_sm_sc_oob_data size");
_Static_assert(offsetof(esp_ble_conn_sc_oob_data_t, r) == offsetof(struct ble_sm_sc_oob_data, r),
               "esp_ble_conn_sc_oob_data_t.r offset mismatch");
_Static_assert(offsetof(esp_ble_conn_sc_oob_data_t, c) == offsetof(struct ble_sm_sc_oob_data, c),
               "esp_ble_conn_sc_oob_data_t.c offset mismatch");
#endif
/* Keep legacy API behavior: report the most recent disconnection reason. */
static uint16_t s_last_disconnect_reason = BLE_CONN_DISCONNECT_REASON_INVALID;
static uint16_t s_last_disconnect_conn_handle = BLE_CONN_HANDLE_INVALID;
#if defined(CONFIG_BLE_CONN_MGR_ROLE_CENTRAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
static SemaphoreHandle_t s_connect_cancel_sem;
static volatile bool s_connect_cancelling;
static bool esp_ble_conn_on_outgoing_connect_failed(uint32_t attempt_id, ble_addr_t *addr);
static bool esp_ble_conn_pending_take(uint32_t attempt_id, ble_addr_t *addr);
#endif
#define BLE_CONN_MGR_LIST_LOCK_TIMEOUT_MS 2000
#define BLE_CONN_EVENT_WAIT_TIMEOUT_MS 5000
#define BLE_CONN_MGR_AUTO_CONNECT_TIMEOUT_MS 30000
/* Only reclaim old bookkeeping when NimBLE has no active initiating procedure. */
#define BLE_CONN_MGR_CONNECT_PENDING_STALE_MS 35000

static int esp_ble_conn_gap_event(struct ble_gap_event *event, void *arg);
static void esp_ble_conn_connect_cb(struct ble_gap_event *event, void *arg, uint32_t attempt_id);
static void esp_ble_conn_gap_chr_changed(uint16_t uuid);
static esp_err_t esp_ble_conn_refresh_adv_if_active(esp_ble_conn_session_t *conn_session);
#if defined(CONFIG_BLE_CONN_MGR_ROLE_CENTRAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
static void esp_ble_conn_peer_gatt_purge(uint16_t conn_handle);
#endif

/* Multi-connection helpers: always compiled for both Central and Peripheral */
static bool esp_ble_conn_mgr_lock(void)
{
    if (!s_mgr_ctx.list_lock) {
        return false;
    }

    return xSemaphoreTake(s_mgr_ctx.list_lock, pdMS_TO_TICKS(BLE_CONN_MGR_LIST_LOCK_TIMEOUT_MS)) == pdTRUE;
}

static void esp_ble_conn_mgr_unlock(void)
{
    if (s_mgr_ctx.list_lock) {
        xSemaphoreGive(s_mgr_ctx.list_lock);
    }
}

static bool esp_ble_conn_gatt_lock(void)
{
    return s_conn_session && s_conn_session->gatt_lock &&
           xSemaphoreTakeRecursive(s_conn_session->gatt_lock, portMAX_DELAY) == pdTRUE;
}

static void esp_ble_conn_gatt_unlock(void)
{
    if (s_conn_session && s_conn_session->gatt_lock) {
        xSemaphoreGiveRecursive(s_conn_session->gatt_lock);
    }
}

static void esp_ble_conn_link_free(esp_ble_conn_link_t *link)
{
    if (!link) {
        return;
    }
    if (link->semaphore) {
        vSemaphoreDelete(link->semaphore);
    }
    if (link->op_mutex) {
        vSemaphoreDelete(link->op_mutex);
    }
    if (link->queue) {
        vQueueDelete(link->queue);
    }
    free(link);
}

/* One outstanding GATT procedure per link. NimBLE allows only one anyway, and
 * `semaphore` is a single binary semaphore: with two tasks in flight, a
 * completion meant for one of them is consumed by the other, which then waits
 * out the full WAIT_DURATION. */
static bool esp_ble_conn_link_op_begin(esp_ble_conn_link_t *link)
{
    if (!link || !link->op_mutex) {
        return false;
    }

    if (xSemaphoreTake(link->op_mutex, pdMS_TO_TICKS(CONFIG_BLE_CONN_MGR_WAIT_DURATION * 1000)) != pdPASS) {
        ESP_LOGW(TAG, "Timed out waiting for an in-flight GATT procedure on conn=%d", link->conn_handle);
        return false;
    }

    /* A previous procedure may have timed out and been answered afterwards. */
    while (xSemaphoreTake(link->semaphore, 0) == pdPASS) {}

    return true;
}

static void esp_ble_conn_link_op_end(esp_ble_conn_link_t *link)
{
    if (link && link->op_mutex) {
        xSemaphoreGive(link->op_mutex);
    }
}

static void esp_ble_conn_link_unref(esp_ble_conn_link_t *link)
{
    bool should_free = false;

    if (!link || !esp_ble_conn_mgr_lock()) {
        return;
    }

    if (link->refcount > 0) {
        link->refcount--;
    }
    if (link->removed && link->refcount == 0) {
        should_free = true;
    }
    esp_ble_conn_mgr_unlock();

    if (should_free) {
        esp_ble_conn_link_free(link);
    }
}

static esp_ble_conn_link_t *esp_ble_conn_link_find_by_handle(uint16_t conn_handle)
{
    esp_ble_conn_link_t *found = NULL;
    esp_ble_conn_link_t *link = NULL;

    if (conn_handle == BLE_CONN_HANDLE_INVALID || conn_handle > BLE_CONN_HANDLE_MAX || !esp_ble_conn_mgr_lock()) {
        return NULL;
    }

    SLIST_FOREACH(link, &s_mgr_ctx.link_list, next) {
        if (link->conn_handle == conn_handle) {
            found = link;
            found->refcount++;
            break;
        }
    }

    esp_ble_conn_mgr_unlock();
    return found;
}

static esp_ble_conn_link_t *esp_ble_conn_link_find_by_peer_addr(const uint8_t peer_addr[6], uint8_t peer_addr_type)
{
    esp_ble_conn_link_t *found = NULL;
    esp_ble_conn_link_t *link = NULL;

    if (!peer_addr || !esp_ble_conn_mgr_lock()) {
        return NULL;
    }

    SLIST_FOREACH(link, &s_mgr_ctx.link_list, next) {
        if (link->peer_addr_type == peer_addr_type &&
                memcmp(link->peer_addr, peer_addr, sizeof(link->peer_addr)) == 0) {
            found = link;
            found->refcount++;
            break;
        }
    }

    esp_ble_conn_mgr_unlock();
    return found;
}

static esp_ble_conn_link_t *esp_ble_conn_link_first(void)
{
    esp_ble_conn_link_t *link = NULL;

    if (!esp_ble_conn_mgr_lock()) {
        return NULL;
    }
    link = SLIST_FIRST(&s_mgr_ctx.link_list);
    if (link) {
        link->refcount++;
    }
    esp_ble_conn_mgr_unlock();
    return link;
}

static esp_ble_conn_link_t *esp_ble_conn_link_add(uint16_t conn_handle, const ble_addr_t *peer_addr)
{
    esp_ble_conn_link_t *link = NULL;
    esp_ble_conn_link_t *exist = NULL;

    if (conn_handle == BLE_CONN_HANDLE_INVALID || conn_handle > BLE_CONN_HANDLE_MAX || !peer_addr) {
        return NULL;
    }

    link = calloc(1, sizeof(esp_ble_conn_link_t));
    if (!link) {
        return NULL;
    }

    link->conn_handle = conn_handle;
    link->disconnect_reason = BLE_CONN_DISCONNECT_REASON_INVALID;
    link->last_read_rc = ESP_OK;
    link->last_notify_rc = ESP_OK;
    link->last_write_rc = ESP_OK;
    link->refcount = 0;
    link->removed = false;
    link->peer_addr_type = peer_addr->type;
    memcpy(link->peer_addr, peer_addr->val, sizeof(link->peer_addr));
    link->semaphore = xSemaphoreCreateBinary();
    link->op_mutex = xSemaphoreCreateMutex();
    link->queue = xQueueCreate(1, sizeof(esp_ble_conn_event_ctx_t));
    if (!link->semaphore || !link->op_mutex || !link->queue) {
        esp_ble_conn_link_free(link);
        return NULL;
    }

    if (!esp_ble_conn_mgr_lock()) {
        esp_ble_conn_link_free(link);
        return NULL;
    }
    SLIST_FOREACH(exist, &s_mgr_ctx.link_list, next) {
        if (exist->conn_handle == conn_handle) {
            exist->refcount++;
            esp_ble_conn_mgr_unlock();
            esp_ble_conn_link_free(link);
            return exist;
        }
    }
    SLIST_INSERT_HEAD(&s_mgr_ctx.link_list, link, next);
    link->refcount = 2; /* list ownership + return reference */
    esp_ble_conn_mgr_unlock();
    return link;
}

static void esp_ble_conn_link_remove(uint16_t conn_handle, uint16_t reason)
{
    esp_ble_conn_link_t *link = NULL;
    esp_ble_conn_link_t *prev = NULL;
    bool should_free = false;

    if (!esp_ble_conn_mgr_lock()) {
        return;
    }

    SLIST_FOREACH(link, &s_mgr_ctx.link_list, next) {
        if (link->conn_handle == conn_handle) {
            break;
        }
        prev = link;
    }

    if (!link) {
        esp_ble_conn_mgr_unlock();
        return;
    }

    link->disconnect_reason = reason;
    s_last_disconnect_reason = reason;
    s_last_disconnect_conn_handle = conn_handle;
    if (prev == NULL) {
        SLIST_REMOVE_HEAD(&s_mgr_ctx.link_list, next);
    } else {
        SLIST_REMOVE_AFTER(prev, next);
    }
    link->removed = true;
    if (link->refcount > 0) {
        link->refcount--;
    }
    if (link->refcount == 0) {
        should_free = true;
    }
    esp_ble_conn_mgr_unlock();
#if defined(CONFIG_BLE_CONN_MGR_ROLE_CENTRAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
    esp_ble_conn_peer_gatt_purge(conn_handle);
#endif
    if (should_free) {
        esp_ble_conn_link_free(link);
    }
}

#if defined(CONFIG_BLE_CONN_MGR_ROLE_CENTRAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
/* Returns true if a connect attempt for addr is pending; age_ms gets its elapsed time. */
static bool esp_ble_conn_pending_find(const ble_addr_t *addr, uint32_t *age_ms)
{
    bool found = false;
    esp_ble_conn_pending_t *pending = NULL;

    if (!addr || !esp_ble_conn_mgr_lock()) {
        return false;
    }

    SLIST_FOREACH(pending, &s_mgr_ctx.pending_list, next) {
        if (pending->peer_addr_type == addr->type &&
                memcmp(pending->peer_addr, addr->val, sizeof(pending->peer_addr)) == 0) {
            found = true;
            if (age_ms) {
                *age_ms = (uint32_t)((esp_timer_get_time() - pending->start_us) / 1000);
            }
            break;
        }
    }

    esp_ble_conn_mgr_unlock();
    return found;
}

static bool esp_ble_conn_pending_remove_stale(void)
{
    esp_ble_conn_pending_t *pending = NULL;
    uint32_t age_ms = 0;

    /* Do not discard bookkeeping for a connect procedure that NimBLE still owns. */
    if (ble_gap_conn_active() || !esp_ble_conn_mgr_lock()) {
        return false;
    }

    pending = SLIST_FIRST(&s_mgr_ctx.pending_list);
    if (pending) {
        age_ms = (uint32_t)((esp_timer_get_time() - pending->start_us) / 1000);
        if (age_ms > BLE_CONN_MGR_CONNECT_PENDING_STALE_MS) {
            SLIST_REMOVE_HEAD(&s_mgr_ctx.pending_list, next);
        } else {
            pending = NULL;
        }
    }
    esp_ble_conn_mgr_unlock();

    if (!pending) {
        return false;
    }
    ESP_LOGW(TAG, "Dropping stale pending connect to "MACSTR" (age=%"PRIu32" ms)",
             MAC2STR(pending->peer_addr), age_ms);
    free(pending);
    return true;
}

static esp_err_t esp_ble_conn_pending_add(const ble_addr_t *addr, uint32_t attempt_id)
{
    esp_ble_conn_pending_t *pending = NULL;

    if (!addr) {
        return ESP_ERR_INVALID_ARG;
    }

    pending = calloc(1, sizeof(esp_ble_conn_pending_t));
    if (!pending) {
        return ESP_ERR_NO_MEM;
    }
    pending->peer_addr_type = addr->type;
    pending->attempt_id = attempt_id;
    memcpy(pending->peer_addr, addr->val, sizeof(pending->peer_addr));
    pending->start_us = esp_timer_get_time();
    if (!esp_ble_conn_mgr_lock()) {
        free(pending);
        return ESP_ERR_TIMEOUT;
    }
    /* Only one pending connection at a time; NimBLE connect-fail event has no peer_addr. */
    if (!SLIST_EMPTY(&s_mgr_ctx.pending_list)) {
        esp_ble_conn_mgr_unlock();
        free(pending);
        return ESP_ERR_INVALID_STATE;
    }

    SLIST_INSERT_HEAD(&s_mgr_ctx.pending_list, pending, next);
    esp_ble_conn_mgr_unlock();
    return ESP_OK;
}
#endif /* CONFIG_BLE_CONN_MGR_ROLE_CENTRAL || CONFIG_BLE_CONN_MGR_ROLE_BOTH */

static bool esp_ble_conn_pending_remove(const ble_addr_t *addr)
{
    esp_ble_conn_pending_t *pending = NULL;
    esp_ble_conn_pending_t *prev = NULL;

    if (!addr || !esp_ble_conn_mgr_lock()) {
        return false;
    }

    SLIST_FOREACH(pending, &s_mgr_ctx.pending_list, next) {
        if (!pending->attempt_id && pending->peer_addr_type == addr->type &&
                memcmp(pending->peer_addr, addr->val, sizeof(pending->peer_addr)) == 0) {
            break;
        }
        prev = pending;
    }

    if (!pending) {
        esp_ble_conn_mgr_unlock();
        return false;
    }

    if (prev == NULL) {
        SLIST_REMOVE_HEAD(&s_mgr_ctx.pending_list, next);
    } else {
        SLIST_REMOVE_AFTER(prev, next);
    }
    esp_ble_conn_mgr_unlock();
    free(pending);
    return true;
}

static uint16_t esp_ble_conn_default_conn_handle(void)
{
    esp_ble_conn_link_t *link = esp_ble_conn_link_first();
    uint16_t conn_handle = BLE_CONN_HANDLE_INVALID;

    if (link) {
        conn_handle = link->conn_handle;
        esp_ble_conn_link_unref(link);
    }
    return conn_handle;
}

#if defined(CONFIG_BLE_CONN_MGR_ROLE_CENTRAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
static size_t esp_ble_conn_link_count(void)
{
    size_t count = 0;
    esp_ble_conn_link_t *link = NULL;

    if (!esp_ble_conn_mgr_lock()) {
        return 0;
    }
    SLIST_FOREACH(link, &s_mgr_ctx.link_list, next) {
        count++;
    }
    esp_ble_conn_mgr_unlock();
    return count;
}
#endif /* CONFIG_BLE_CONN_MGR_ROLE_CENTRAL || CONFIG_BLE_CONN_MGR_ROLE_BOTH */

static uint16_t esp_ble_conn_resolve_data_conn_handle(const esp_ble_conn_data_t *data)
{
    if (data && data->write_conn_id != BLE_CONN_HANDLE_INVALID) {
        if (data->write_conn_id == 0) {
            /* Backward compatibility: keep 0 as "unspecified" unless handle 0 actually exists. */
            esp_ble_conn_link_t *link_zero = esp_ble_conn_link_find_by_handle(0);
            if (!link_zero) {
                return esp_ble_conn_default_conn_handle();
            }
            esp_ble_conn_link_unref(link_zero);
        }
        return data->write_conn_id;
    }
    return esp_ble_conn_default_conn_handle();
}

static void esp_ble_conn_cleanup_pending_and_links(void)
{
    esp_ble_conn_pending_t *pending = NULL;
    esp_ble_conn_link_t *link = NULL;
    struct esp_ble_conn_link_list_t links_to_free;

    SLIST_INIT(&links_to_free);

    if (!esp_ble_conn_mgr_lock()) {
        return;
    }

    while (!SLIST_EMPTY(&s_mgr_ctx.pending_list)) {
        pending = SLIST_FIRST(&s_mgr_ctx.pending_list);
        SLIST_REMOVE_HEAD(&s_mgr_ctx.pending_list, next);
        free(pending);
    }

    while (!SLIST_EMPTY(&s_mgr_ctx.link_list)) {
        link = SLIST_FIRST(&s_mgr_ctx.link_list);
        SLIST_REMOVE_HEAD(&s_mgr_ctx.link_list, next);
        link->removed = true;
        if (link->refcount > 0) {
            link->refcount--;
        }
        if (link->refcount == 0) {
            SLIST_INSERT_HEAD(&links_to_free, link, next);
        }
    }

    esp_ble_conn_mgr_unlock();
    while (!SLIST_EMPTY(&links_to_free)) {
        link = SLIST_FIRST(&links_to_free);
        SLIST_REMOVE_HEAD(&links_to_free, next);
        esp_ble_conn_link_free(link);
    }
}

static void esp_ble_conn_set_default_adv_params(esp_ble_conn_session_t *conn_session)
{
    if (!conn_session) {
        return;
    }
    memset(&conn_session->adv_params_cfg, 0, sizeof(conn_session->adv_params_cfg));
    conn_session->adv_params_cfg.itvl_min = 0x100;
    conn_session->adv_params_cfg.itvl_max = 0x100;
    conn_session->adv_params_cfg.conn_mode = ESP_BLE_CONN_ADV_CONN_MODE_UND;
    conn_session->adv_params_cfg.disc_mode = ESP_BLE_CONN_ADV_DISC_MODE_GEN;
    conn_session->adv_params_cfg.own_addr_type = ESP_BLE_CONN_ADDR_RANDOM;
#if defined(CONFIG_BLE_CONN_MGR_EXTENDED_ADV)
    conn_session->adv_params_cfg.adv_handle = 0;
    conn_session->adv_params_cfg.primary_phy = ESP_BLE_CONN_PHY_1M;
    conn_session->adv_params_cfg.secondary_phy = ESP_BLE_CONN_PHY_2M;
    conn_session->adv_params_cfg.sid = 2;
    conn_session->adv_params_cfg.tx_power = 127;  /* 127 = use stack default */
    conn_session->adv_params_cfg.adv_event_properties = CONFIG_BLE_CONN_MGR_EXTENDED_ADV_CAP;
    conn_session->adv_params_cfg.ext_adv_cap = conn_session->adv_params_cfg.adv_event_properties;
#else
    conn_session->adv_params_cfg.adv_handle = 0;
    conn_session->adv_params_cfg.primary_phy = ESP_BLE_CONN_PHY_1M;
    conn_session->adv_params_cfg.secondary_phy = ESP_BLE_CONN_PHY_1M;
    conn_session->adv_params_cfg.sid = 0;
    conn_session->adv_params_cfg.tx_power = 127;
    conn_session->adv_params_cfg.adv_event_properties = 0;
    conn_session->adv_params_cfg.ext_adv_cap = 0;
#endif
}

#if defined(CONFIG_BLE_CONN_MGR_ROLE_CENTRAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
static void esp_ble_conn_chr_uuid_del(chr_uuid_t *chr);

typedef struct {
    esp_ble_conn_session_t *conn_session;
    uint16_t conn_handle;
    uint16_t disc_chr_cursor;     /* Discovery state: 0=done, 1=continue to chrs/dscs, else=last chr val_handle */
    uint16_t svc_start_handle;    /* Current service; avoids retaining a cache pointer across disconnect */
} esp_ble_conn_disc_ctx_t;

static void esp_ble_conn_disc_chrs(esp_ble_conn_disc_ctx_t *ctx);
static void esp_ble_conn_disc_dscs(esp_ble_conn_disc_ctx_t *ctx);

static esp_err_t esp_ble_conn_on_gatts_attr_value_set(uint16_t conn_handle, uint16_t attr_handle,
                                                       const ble_uuid_t *ble_uuid, uint16_t outlen, uint8_t *outbuf);

static void esp_ble_conn_disc_complete(esp_ble_conn_disc_ctx_t *ctx, int rc)
{
    if (rc != ESP_OK) {
        ESP_LOGE(TAG, "Error: Service discovery failed; rc=%d, conn_handle=%d", rc, ctx->conn_handle);
        ble_gap_terminate(ctx->conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    } else {
        ESP_LOGD(TAG, "Service discovery complete; rc=%d, conn_handle=%d", rc, ctx->conn_handle);
        {
            uint16_t conn_handle = ctx->conn_handle;
            esp_event_post(BLE_CONN_MGR_EVENTS, ESP_BLE_CONN_EVENT_DISC_COMPLETE,
                           &conn_handle, sizeof(conn_handle), portMAX_DELAY);
        }
    }
    free(ctx);
}

static int esp_ble_conn_svc_is_empty(const svc_uuid_t *svc)
{
    return svc->gatt_svc.end_handle <= svc->gatt_svc.start_handle;
}

static svc_uuid_t *esp_ble_conn_svc_find_uuid(esp_ble_conn_session_t *conn_session, uint16_t conn_handle,
                                               const ble_uuid_t *uuid)
{
    svc_uuid_t *svc = NULL;

    SLIST_FOREACH(svc, &conn_session->uuid_list, next) {
        if (svc->conn_handle == conn_handle &&
                ble_uuid_cmp(&svc->gatt_svc.uuid.u, uuid) == 0) {
            return svc;
        }
    }

    return NULL;
}

static svc_uuid_t *esp_ble_conn_svc_find_prev(esp_ble_conn_session_t *conn_session, uint16_t conn_handle,
                                               uint16_t svc_start_handle)
{
    svc_uuid_t *prev = NULL;
    svc_uuid_t *svc = NULL;

    prev = NULL;
    SLIST_FOREACH(svc, &conn_session->uuid_list, next) {
        if (svc->conn_handle != conn_handle) {
            continue;
        }
        if (svc->gatt_svc.start_handle >= svc_start_handle) {
            break;
        }

        prev = svc;
    }

    return prev;
}

static svc_uuid_t *esp_ble_conn_svc_find(esp_ble_conn_session_t *conn_session, uint16_t conn_handle,
                                         uint16_t svc_start_handle, svc_uuid_t **out_prev)
{
    svc_uuid_t *prev = NULL;
    svc_uuid_t *svc = NULL;

    prev = esp_ble_conn_svc_find_prev(conn_session, conn_handle, svc_start_handle);
    if (prev == NULL) {
        SLIST_FOREACH(svc, &conn_session->uuid_list, next) {
            if (svc->conn_handle == conn_handle) {
                break;
            }
        }
    } else {
        svc = SLIST_NEXT(prev, next);
        while (svc != NULL && svc->conn_handle != conn_handle) {
            svc = SLIST_NEXT(svc, next);
        }
    }

    if (svc != NULL && svc->gatt_svc.start_handle != svc_start_handle) {
        svc = NULL;
    }

    if (out_prev != NULL) {
        *out_prev = prev;
    }
    return svc;
}

static svc_uuid_t *esp_ble_conn_svc_find_range(esp_ble_conn_session_t *conn_session, uint16_t conn_handle,
                                               uint16_t attr_handle)
{
    svc_uuid_t *svc = NULL;

    SLIST_FOREACH(svc, &conn_session->uuid_list, next) {
        if (svc->conn_handle == conn_handle &&
                svc->gatt_svc.start_handle <= attr_handle &&
                svc->gatt_svc.end_handle >= attr_handle) {
            return svc;
        }
    }

    return NULL;
}

static esp_err_t esp_ble_conn_svc_add(esp_ble_conn_session_t *conn_session, uint16_t conn_handle,
                                      const struct ble_gatt_svc *gatt_svc)
{
    svc_uuid_t *prev = NULL;
    svc_uuid_t *svc = NULL;
    esp_ble_conn_link_t *link = NULL;

    if (!esp_ble_conn_gatt_lock()) {
        return ESP_ERR_TIMEOUT;
    }
    link = esp_ble_conn_link_find_by_handle(conn_handle);
    if (!link) {
        esp_ble_conn_gatt_unlock();
        return BLE_HS_ENOTCONN;
    }
    esp_ble_conn_link_unref(link);
    svc = esp_ble_conn_svc_find(conn_session, conn_handle, gatt_svc->start_handle, &prev);
    if (svc != NULL) {
        ESP_LOGW(TAG, "Service already discovered, conn=%u start handle=%d",
                 (unsigned)conn_handle, gatt_svc->start_handle);
        esp_ble_conn_gatt_unlock();
        return ESP_OK;
    }

    svc = calloc(1, sizeof(svc_uuid_t));
    if (svc == NULL) {
        ESP_LOGE(TAG, "Service discovered out of memory, start handle=%d", gatt_svc->start_handle);
        esp_ble_conn_gatt_unlock();
        return ESP_ERR_NO_MEM;
    }
    svc->conn_handle = conn_handle;
    svc->gatt_svc = *gatt_svc;
    SLIST_INIT(&svc->chrs);

    if (prev == NULL) {
        SLIST_INSERT_HEAD(&conn_session->uuid_list, svc, next);
    } else {
        SLIST_INSERT_AFTER(prev, svc, next);
    }

    esp_ble_conn_gatt_unlock();
    return ESP_OK;
}

static void esp_ble_conn_svc_uuid_del(svc_uuid_t *svc)
{
    chr_uuid_t *chr;

    while ((chr = SLIST_FIRST(&svc->chrs)) != NULL) {
        SLIST_REMOVE_HEAD(&svc->chrs, next);
        esp_ble_conn_chr_uuid_del(chr);
    }
}

static void esp_ble_conn_peer_gatt_purge(uint16_t conn_handle)
{
    svc_uuid_t *svc = NULL;
    svc_uuid_t *tmp = NULL;
    attr_mbuf_t *attr = NULL;
    attr_mbuf_t *attr_tmp = NULL;

    if (!s_conn_session || conn_handle == BLE_CONN_HANDLE_INVALID) {
        return;
    }
    if (!esp_ble_conn_gatt_lock()) {
        ESP_LOGW(TAG, "Timed out purging peer GATT cache conn=%u", (unsigned)conn_handle);
        return;
    }

    SLIST_FOREACH_SAFE(svc, &s_conn_session->uuid_list, next, tmp) {
        if (svc->conn_handle != conn_handle) {
            continue;
        }
        SLIST_REMOVE(&s_conn_session->uuid_list, svc, svc_uuid_t, next);
        esp_ble_conn_svc_uuid_del(svc);
        free(svc);
    }
    SLIST_FOREACH_SAFE(attr, &s_conn_session->mbuf_list, next, attr_tmp) {
        if (attr->conn_handle != conn_handle) {
            continue;
        }
        SLIST_REMOVE(&s_conn_session->mbuf_list, attr, attr_mbuf_t, next);
        free(attr->outbuf);
        free(attr);
    }
    esp_ble_conn_gatt_unlock();
}

static esp_err_t esp_ble_conn_svc_disced(uint16_t conn_handle, const struct ble_gatt_error *error, const struct ble_gatt_svc *service, void *arg)
{
    esp_ble_conn_disc_ctx_t *ctx = arg;
    esp_ble_conn_session_t *conn_session = ctx->conn_session;
    esp_err_t rc = ESP_OK;

    (void)conn_handle;

    switch (error->status) {
    case 0:
        rc = esp_ble_conn_svc_add(conn_session, ctx->conn_handle, service);
        break;

    case BLE_HS_EDONE:
        /* All services discovered; start discovering characteristics */
        if (ctx->disc_chr_cursor) {
            esp_ble_conn_disc_chrs(ctx);
        }
        break;

    default:
        rc = error->status;
        break;
    }

    if (rc != ESP_OK) {
        ESP_LOGE(TAG, "Abort services discovered rc=%d", rc);
        esp_ble_conn_disc_complete(ctx, rc);
    }

    return rc;
}

static void esp_ble_conn_disc_svcs(esp_ble_conn_disc_ctx_t *ctx)
{
    /* A controller can reuse an ACL handle after disconnect. Never merge a
     * fresh discovery with stale entries left by that handle. */
    esp_ble_conn_peer_gatt_purge(ctx->conn_handle);
    ctx->disc_chr_cursor = 1;
    esp_err_t rc = ble_gattc_disc_all_svcs(ctx->conn_handle, esp_ble_conn_svc_disced, ctx);
    if (rc != 0) {
        ESP_LOGE(TAG, "Failed to discover services, rc=%d", rc);
        esp_ble_conn_disc_complete(ctx, rc);
    }
}

static uint16_t esp_ble_conn_chr_end_handle(const svc_uuid_t *svc, const chr_uuid_t *chr)
{
    const chr_uuid_t *next_chr = NULL;

    next_chr = SLIST_NEXT(chr, next);
    if (next_chr != NULL) {
        return next_chr->chr.def_handle - 1;
    } else {
        return svc->gatt_svc.end_handle;
    }
}

static int esp_ble_conn_chr_is_empty(const svc_uuid_t *svc, const chr_uuid_t *chr)
{
    return esp_ble_conn_chr_end_handle(svc, chr) <= chr->chr.val_handle;
}

static chr_uuid_t *esp_ble_conn_chr_find_uuid(esp_ble_conn_session_t *conn_session, uint16_t conn_handle,
                                              const ble_uuid_t *svc_uuid, const ble_uuid_t *chr_uuid)
{
    svc_uuid_t *svc = NULL;
    chr_uuid_t *chr = NULL;

    svc = esp_ble_conn_svc_find_uuid(conn_session, conn_handle, svc_uuid);
    if (svc == NULL) {
        return NULL;
    }

    SLIST_FOREACH(chr, &svc->chrs, next) {
        if (ble_uuid_cmp(&chr->chr.uuid.u, chr_uuid) == 0) {
            return chr;
        }
    }

    return NULL;
}

static chr_uuid_t *esp_ble_conn_chr_uuid_find_prev(const svc_uuid_t *svc, uint16_t chr_val_handle)
{
    chr_uuid_t *prev = NULL;
    chr_uuid_t *chr = NULL;

    prev = NULL;
    SLIST_FOREACH(chr, &svc->chrs, next) {
        if (chr->chr.val_handle >= chr_val_handle) {
            break;
        }

        prev = chr;
    }

    return prev;
}

static chr_uuid_t *esp_ble_conn_chr_uuid_find(const svc_uuid_t *svc, uint16_t chr_val_handle, chr_uuid_t **out_prev)
{
    chr_uuid_t *prev = NULL;
    chr_uuid_t *chr = NULL;

    prev = esp_ble_conn_chr_uuid_find_prev(svc, chr_val_handle);
    if (prev == NULL) {
        chr = SLIST_FIRST(&svc->chrs);
    } else {
        chr = SLIST_NEXT(prev, next);
    }

    if (chr != NULL && chr->chr.val_handle != chr_val_handle) {
        chr = NULL;
    }

    if (out_prev != NULL) {
        *out_prev = prev;
    }

    return chr;
}

static void esp_ble_conn_chr_uuid_del(chr_uuid_t *chr)
{
    dsc_uuid_t *dsc = NULL;

    while ((dsc = SLIST_FIRST(&chr->dscs)) != NULL) {
        SLIST_REMOVE_HEAD(&chr->dscs, next);
        free(dsc);
    }

    free(chr);
}

static esp_err_t esp_ble_conn_chr_uuid_add(esp_ble_conn_session_t *conn_session, uint16_t conn_handle,
                                           uint16_t svc_start_handle, const struct ble_gatt_chr *gatt_chr)
{
    chr_uuid_t *prev = NULL;
    chr_uuid_t *chr = NULL;
    svc_uuid_t *svc = NULL;
    esp_ble_conn_link_t *link = NULL;

    if (!esp_ble_conn_gatt_lock()) {
        return ESP_ERR_TIMEOUT;
    }
    link = esp_ble_conn_link_find_by_handle(conn_handle);
    if (!link) {
        esp_ble_conn_gatt_unlock();
        return BLE_HS_ENOTCONN;
    }
    esp_ble_conn_link_unref(link);
    svc = esp_ble_conn_svc_find(conn_session, conn_handle, svc_start_handle, NULL);
    if (svc == NULL) {
        ESP_LOGE(TAG, "Can't find service for discovered characteristic %d", svc_start_handle);
        esp_ble_conn_gatt_unlock();
        return BLE_HS_EUNKNOWN;
    }

    chr = esp_ble_conn_chr_uuid_find(svc, gatt_chr->def_handle, &prev);
    if (chr != NULL) {
        ESP_LOGW(TAG, "Characteristic already discovered %d", gatt_chr->def_handle);
        esp_ble_conn_gatt_unlock();
        return ESP_OK;
    }

    chr = calloc(1, sizeof(chr_uuid_t));
    if (chr == NULL) {
        ESP_LOGE(TAG, "Out of memory %d %d", svc_start_handle, gatt_chr->def_handle);
        esp_ble_conn_gatt_unlock();
        return BLE_HS_ENOMEM;
    }
    chr->chr = *gatt_chr;
    SLIST_INIT(&chr->dscs);

    if (prev == NULL) {
        SLIST_INSERT_HEAD(&svc->chrs, chr, next);
    } else {
        SLIST_INSERT_AFTER(prev, chr, next);
    }

    esp_ble_conn_gatt_unlock();
    return 0;
}

static esp_err_t esp_ble_conn_chr_disced(uint16_t conn_handle, const struct ble_gatt_error *error, const struct ble_gatt_chr *chr, void *arg)
{
    esp_ble_conn_disc_ctx_t *ctx = arg;
    esp_ble_conn_session_t *conn_session = ctx->conn_session;
    esp_err_t rc = ESP_OK;

    (void)conn_handle;

    switch (error->status) {
    case 0:
        rc = esp_ble_conn_chr_uuid_add(conn_session, ctx->conn_handle,
                                       ctx->svc_start_handle, chr);
        break;

    case BLE_HS_EDONE:
        /* All characteristics in this service discovered; start discovering characteristics in the next service */
        if (ctx->disc_chr_cursor) {
            esp_ble_conn_disc_chrs(ctx);
        }
        break;

    default:
        rc = error->status;
        break;
    }

    if (rc != 0) {
        ESP_LOGE(TAG, "Abort characteristics in this service discovery rc=%d", rc);
        esp_ble_conn_disc_complete(ctx, rc);
    }

    return rc;
}

static void esp_ble_conn_disc_chrs(esp_ble_conn_disc_ctx_t *ctx)
{
    esp_ble_conn_session_t *conn_session = ctx->conn_session;
    svc_uuid_t *svc = NULL;
    esp_err_t rc = ESP_OK;
    uint16_t start_handle = 0;
    uint16_t end_handle = 0;

    if (!esp_ble_conn_gatt_lock()) {
        esp_ble_conn_disc_complete(ctx, ESP_ERR_TIMEOUT);
        return;
    }
    SLIST_FOREACH(svc, &conn_session->uuid_list, next) {
        if (svc->conn_handle != ctx->conn_handle) {
            continue;
        }
        if (!esp_ble_conn_svc_is_empty(svc) && SLIST_EMPTY(&svc->chrs)) {
            start_handle = svc->gatt_svc.start_handle;
            end_handle = svc->gatt_svc.end_handle;
            ctx->svc_start_handle = start_handle;
            esp_ble_conn_gatt_unlock();
            rc = ble_gattc_disc_all_chrs(ctx->conn_handle, start_handle, end_handle,
                                         esp_ble_conn_chr_disced, ctx);
            if (rc != 0) {
                ESP_LOGE(TAG, "Abort the discovered service that contains undiscovered characteristics rc=%d", rc);
                esp_ble_conn_disc_complete(ctx, rc);
            }
            return;
        }
    }
    esp_ble_conn_gatt_unlock();

    /* All characteristics discovered, start discovering descriptors */
    esp_ble_conn_disc_dscs(ctx);
}

static dsc_uuid_t *esp_ble_conn_dsc_find_uuid(esp_ble_conn_session_t *conn_session, uint16_t conn_handle,
                                              const ble_uuid_t *svc_uuid,
                                              const ble_uuid_t *chr_uuid, const ble_uuid_t *dsc_uuid)
{
    chr_uuid_t *chr = NULL;
    dsc_uuid_t *dsc = NULL;

    chr = esp_ble_conn_chr_find_uuid(conn_session, conn_handle, svc_uuid, chr_uuid);
    if (chr == NULL) {
        return NULL;
    }

    SLIST_FOREACH(dsc, &chr->dscs, next) {
        if (ble_uuid_cmp(&dsc->dsc.uuid.u, dsc_uuid) == 0) {
            return dsc;
        }
    }

    return NULL;
}

static dsc_uuid_t *esp_ble_conn_dsc_uuid_find_prev(const chr_uuid_t *chr, uint16_t dsc_handle)
{
    dsc_uuid_t *prev = NULL;
    dsc_uuid_t *dsc = NULL;

    prev = NULL;
    SLIST_FOREACH(dsc, &chr->dscs, next) {
        if (dsc->dsc.handle >= dsc_handle) {
            break;
        }

        prev = dsc;
    }

    return prev;
}

static dsc_uuid_t *esp_ble_conn_dsc_uuid_find(const chr_uuid_t *chr, uint16_t dsc_handle, dsc_uuid_t **out_prev)
{
    dsc_uuid_t *prev = NULL;
    dsc_uuid_t *dsc = NULL;

    prev = esp_ble_conn_dsc_uuid_find_prev(chr, dsc_handle);
    if (prev == NULL) {
        dsc = SLIST_FIRST(&chr->dscs);
    } else {
        dsc = SLIST_NEXT(prev, next);
    }

    if (dsc != NULL && dsc->dsc.handle != dsc_handle) {
        dsc = NULL;
    }

    if (out_prev != NULL) {
        *out_prev = prev;
    }
    return dsc;
}

static esp_err_t esp_ble_conn_dsc_uuid_add(esp_ble_conn_session_t *conn_session, uint16_t conn_handle,
                                           uint16_t chr_val_handle, const struct ble_gatt_dsc *gatt_dsc)
{
    dsc_uuid_t *prev = NULL;
    dsc_uuid_t *dsc = NULL;
    svc_uuid_t *svc = NULL;
    chr_uuid_t *chr = NULL;
    esp_ble_conn_link_t *link = NULL;

    if (!esp_ble_conn_gatt_lock()) {
        return ESP_ERR_TIMEOUT;
    }
    link = esp_ble_conn_link_find_by_handle(conn_handle);
    if (!link) {
        esp_ble_conn_gatt_unlock();
        return BLE_HS_ENOTCONN;
    }
    esp_ble_conn_link_unref(link);
    svc = esp_ble_conn_svc_find_range(conn_session, conn_handle, chr_val_handle);
    if (svc == NULL) {
        ESP_LOGE(TAG, "Can't find service for discovered descriptor %d %d", chr_val_handle, gatt_dsc->handle);
        esp_ble_conn_gatt_unlock();
        return BLE_HS_EUNKNOWN;
    }

    chr = esp_ble_conn_chr_uuid_find(svc, chr_val_handle, NULL);
    if (chr == NULL) {
        ESP_LOGE(TAG, "Can't find characteristic for discovered descriptor %d %d", chr_val_handle, gatt_dsc->handle);
        esp_ble_conn_gatt_unlock();
        return BLE_HS_EUNKNOWN;
    }

    dsc = esp_ble_conn_dsc_uuid_find(chr, gatt_dsc->handle, &prev);
    if (dsc != NULL) {
        ESP_LOGW(TAG, "Descriptor already discovered %d %d", chr_val_handle, gatt_dsc->handle);
        esp_ble_conn_gatt_unlock();
        return ESP_OK;
    }

    dsc = calloc(1, sizeof(dsc_uuid_t));
    if (dsc == NULL) {
        ESP_LOGE(TAG, "Out of memory %d %d", chr_val_handle, gatt_dsc->handle);
        esp_ble_conn_gatt_unlock();
        return BLE_HS_ENOMEM;
    }
    dsc->dsc = *gatt_dsc;

    if (prev == NULL) {
        SLIST_INSERT_HEAD(&chr->dscs, dsc, next);
    } else {
        SLIST_INSERT_AFTER(prev, dsc, next);
    }

    esp_ble_conn_gatt_unlock();
    return ESP_OK;
}

static esp_err_t esp_ble_conn_dsc_disced(uint16_t conn_handle, const struct ble_gatt_error *error, uint16_t chr_val_handle, const struct ble_gatt_dsc *dsc, void *arg)
{
    esp_ble_conn_disc_ctx_t *ctx = arg;
    esp_ble_conn_session_t *conn_session = ctx->conn_session;
    esp_err_t rc = ESP_OK;

    (void)conn_handle;

    switch (error->status) {
    case 0:
        rc = esp_ble_conn_dsc_uuid_add(conn_session, ctx->conn_handle, chr_val_handle, dsc);
        break;

    case BLE_HS_EDONE:
        /* All descriptors in this characteristic discovered; start discovering
        * descriptors in the next characteristic.
        */
        if (ctx->disc_chr_cursor > 0) {
            esp_ble_conn_disc_dscs(ctx);
        }
        break;

    default:
        rc = error->status;
        break;
    }

    if (rc != ESP_OK) {
        ESP_LOGE(TAG, "Abort descriptors in this characteristic discovery rc=%d", rc);
        esp_ble_conn_disc_complete(ctx, rc);
    }

    return rc;
}

static void esp_ble_conn_disc_dscs(esp_ble_conn_disc_ctx_t *ctx)
{
    esp_ble_conn_session_t *conn_session = ctx->conn_session;
    chr_uuid_t *chr = NULL;
    svc_uuid_t *svc = NULL;
    esp_err_t rc = ESP_OK;
    uint16_t chr_val_handle = 0;
    uint16_t chr_end_handle = 0;

    if (!esp_ble_conn_gatt_lock()) {
        esp_ble_conn_disc_complete(ctx, ESP_ERR_TIMEOUT);
        return;
    }
    SLIST_FOREACH(svc, &conn_session->uuid_list, next) {
        if (svc->conn_handle != ctx->conn_handle) {
            continue;
        }
        SLIST_FOREACH(chr, &svc->chrs, next) {
            if (!esp_ble_conn_chr_is_empty(svc, chr) &&
                    SLIST_EMPTY(&chr->dscs) &&
                    ctx->disc_chr_cursor <= chr->chr.def_handle) {
                chr_val_handle = chr->chr.val_handle;
                chr_end_handle = esp_ble_conn_chr_end_handle(svc, chr);
                ctx->disc_chr_cursor = chr_val_handle;
                esp_ble_conn_gatt_unlock();
                rc = ble_gattc_disc_all_dscs(ctx->conn_handle, chr_val_handle, chr_end_handle,
                                             esp_ble_conn_dsc_disced, ctx);
                if (rc != ESP_OK) {
                    ESP_LOGE(TAG, "Abort discovered characteristics that contains undiscovered descriptors rc=%d", rc);
                    esp_ble_conn_disc_complete(ctx, rc);
                    return;
                }
                return;
            }
        }
    }
    esp_ble_conn_gatt_unlock();

    /* All descriptors discovered. */
    esp_ble_conn_disc_complete(ctx, ESP_OK);
}

static esp_err_t esp_ble_conn_scan(esp_ble_conn_session_t *conn_session)
{
    esp_err_t rc = ESP_OK;
    uint8_t own_addr_type;
    struct ble_gap_disc_params disc_params = {0};
    ble_addr_t addr;

    if (conn_session == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (conn_session->scan_params_set) {
        /* Extended scan PHY masks apply only when NimBLE extended GAP is enabled. */
#if !BLE_CONN_MGR_NIMBLE_USE_EXT_GAP
        (void)conn_session->scan_params_cfg.scan_phys;
#endif
        disc_params.itvl = conn_session->scan_params_cfg.itvl;
        disc_params.window = conn_session->scan_params_cfg.window;
        disc_params.filter_policy = conn_session->scan_params_cfg.filter_policy;
        disc_params.passive = conn_session->scan_params_cfg.passive ? 1 : 0;
        disc_params.filter_duplicates = conn_session->scan_params_cfg.filter_duplicates ? 1 : 0;
        disc_params.limited = conn_session->scan_params_cfg.limited ? 1 : 0;
        own_addr_type = conn_session->scan_params_cfg.own_addr_type;
        /* HCI requires scan window <= scan interval when both are non-zero. */
        if (disc_params.itvl != 0 && disc_params.window != 0 && disc_params.window > disc_params.itvl) {
            ESP_LOGW(TAG, "Scan window > interval; clamping window to interval (itvl=%u window=%u)",
                     (unsigned)disc_params.itvl, (unsigned)disc_params.window);
            disc_params.window = disc_params.itvl;
        }
    } else {
        disc_params.itvl = 0;
        disc_params.window = 0;
        disc_params.filter_policy = 0;
        disc_params.passive = 1;
        disc_params.filter_duplicates = 1;
        disc_params.limited = 0;
        own_addr_type = conn_session->own_addr_type;
    }

    /* When scanning with random address, ensure a random address is set for the controller */
    if (own_addr_type == ESP_BLE_CONN_ADDR_RANDOM) {
        rc = ble_hs_id_gen_rnd(1, &addr);
        if (rc != 0) {
            ESP_LOGE(TAG, "Generate random address for scan error; rc=%d", rc);
            return ESP_FAIL;
        }
        rc = ble_hs_id_set_rnd(addr.val);
        if (rc != 0) {
            ESP_LOGE(TAG, "Set random address for scan error; rc=%d", rc);
            return ESP_FAIL;
        }
    }

#if BLE_CONN_MGR_NIMBLE_USE_EXT_GAP
    {
        struct ble_gap_ext_disc_params uncoded = {0};
        struct ble_gap_ext_disc_params coded = {0};
        struct ble_gap_ext_disc_params *p_uncoded = NULL;
        struct ble_gap_ext_disc_params *p_coded = NULL;
        uint8_t scan_phys = conn_session->scan_params_set ? conn_session->scan_params_cfg.scan_phys : 0;
        bool scan_1m = (scan_phys == 0) || (scan_phys & ESP_BLE_CONN_PHY_MASK_1M);
        bool scan_coded = (scan_phys & ESP_BLE_CONN_PHY_MASK_CODED) != 0;

        uncoded.itvl = disc_params.itvl;
        uncoded.window = disc_params.window;
        uncoded.passive = disc_params.passive;
        /* Keep observer mode enabled by default; no public scan_params knob for this yet. */
        uncoded.disable_observer_mode = 0;
        coded = uncoded;

        if (scan_1m) {
            p_uncoded = &uncoded;
        }
        if (scan_coded) {
            p_coded = &coded;
        }
        if (!p_uncoded && !p_coded) {
            p_uncoded = &uncoded;
        }

        rc = ble_gap_ext_disc(own_addr_type, 0, 0,
                              disc_params.filter_duplicates,
                              disc_params.filter_policy,
                              disc_params.limited,
                              p_uncoded, p_coded,
                              esp_ble_conn_gap_event, conn_session);
    }
#else
    rc = ble_gap_disc(own_addr_type, BLE_HS_FOREVER, &disc_params, esp_ble_conn_gap_event, conn_session);
#endif
    if (rc == 0) {
        return ESP_OK;
    }
    /* EALREADY: already scanning. EBUSY: a connect attempt owns the master GAP procedure. */
    if (rc == BLE_HS_EALREADY || rc == BLE_HS_EBUSY) {
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGE(TAG, "Error initiating GAP discovery procedure; rc=%d", rc);
    return ESP_FAIL;
}

static void esp_ble_conn_post_connect_failed(const ble_addr_t *addr, int status, uint32_t attempt_id)
{
    if (!addr) {
        return;
    }

    blecm_evt_connect_failed_t event = {
        .status = status,
        .peer_addr_type = addr->type,
        .attempt_id = attempt_id,
    };
    memcpy(event.peer_addr, addr->val, sizeof(event.peer_addr));
    esp_event_post(BLE_CONN_MGR_EVENTS, ESP_BLE_CONN_EVENT_CONNECT_FAILED,
                   &event, sizeof(event), portMAX_DELAY);
}

/* NimBLE saves cb_arg on the ACL, including across connection reattempts. Use
 * the ID itself, never a pointer to pending storage that cancellation frees. */
static int esp_ble_conn_tracked_gap_event(struct ble_gap_event *event, void *arg)
{
    uint32_t attempt_id = (uint32_t)(uintptr_t)arg;
    ble_addr_t addr;

    if (!event || !attempt_id || !s_conn_session) {
        return 0;
    }
    if (event->type == BLE_GAP_EVENT_DISCONNECT ||
            (event->type == BLE_GAP_EVENT_CONNECT && event->connect.status)) {
        /* Some NimBLE reattempt failures arrive as DISCONNECT before CONNECT. */
        if (esp_ble_conn_on_outgoing_connect_failed(attempt_id, &addr)) {
            int status = event->type == BLE_GAP_EVENT_CONNECT ? event->connect.status : event->disconnect.reason;
            esp_ble_conn_post_connect_failed(&addr, status, attempt_id);
        }
        return 0;
    }
    if (event->type != BLE_GAP_EVENT_CONNECT) {
        return 0;
    }

    uint16_t handle = event->connect.conn_handle;
    bool accepted = esp_ble_conn_pending_take(attempt_id, NULL);
    /* A delayed callback can name a recycled handle, even for the same peer.
     * Verify the live ACL's callback and token before acting on that handle. */
    ble_hs_lock();
    struct ble_hs_conn *conn = ble_hs_conn_find(handle);
    bool owned = conn && conn->bhc_cb == esp_ble_conn_tracked_gap_event && conn->bhc_cb_arg == arg;
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 3, 0)
    if (owned && !accepted) {
        (void)ble_gap_terminate_with_conn(conn, BLE_ERR_REM_USER_CONN_TERM);
    }
    ble_hs_unlock();
#else
    ble_hs_unlock();
    /* Older hosts only expose the locking API. GAP runs on the host task. */
    if (owned && !accepted) {
        (void)ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
    }
#endif
    /* Only accepted links switch to the session callback for MTU, security,
     * data and disconnect. A retired ACL's disconnect stays isolated here. */
    if (owned && accepted && ble_gap_set_event_cb(handle, esp_ble_conn_gap_event, s_conn_session) == 0) {
        esp_ble_conn_connect_cb(event, s_conn_session, attempt_id);
    }
    return 0;
}

static esp_err_t esp_ble_conn_do_connect(const ble_addr_t *addr, int32_t duration_ms, uint32_t attempt_id)
{
    esp_ble_conn_link_t *exist_link = NULL;
    esp_err_t rc = ESP_OK;
    /* 31.25–32.5 ms interval, latency 1. Supervision must survive dual ACL
     * (phone NUS + Tag) plus scan; 200 ms (20) dropped the Tag link under load. */
    struct ble_gap_conn_params conn_params = {
        .scan_itvl = 0x12,
        .scan_window = 0x11,
        .itvl_min = 25,
        .itvl_max = 26,
        .latency = 1,
        .supervision_timeout = 200
    };

    if (!addr || !s_conn_session || duration_ms <= 0) {
        return ESP_ERR_INVALID_ARG;
    }

    if (esp_ble_conn_link_count() >= CONFIG_BLE_CONN_MGR_MAX_CONNECTIONS) {
        ESP_LOGW(TAG, "Reach max connections=%d, skip connect", CONFIG_BLE_CONN_MGR_MAX_CONNECTIONS);
        return ESP_ERR_INVALID_STATE;
    }

    exist_link = esp_ble_conn_link_find_by_peer_addr(addr->val, addr->type);
    if (exist_link) {
        esp_ble_conn_link_unref(exist_link);
        ESP_LOGD(TAG, "Peer already connected, skip connect");
        return ESP_ERR_INVALID_STATE;
    }

    /* A lost completion event can leave the singleton occupied by a different peer.
     * Reclaim that stale entry before applying address-specific and singleton checks. */
    (void)esp_ble_conn_pending_remove_stale();

    if (esp_ble_conn_pending_find(addr, NULL)) {
        ESP_LOGD(TAG, "Peer already pending, skip connect");
        return ESP_ERR_INVALID_STATE;
    }

    if (esp_ble_conn_mgr_lock()) {
        if (!SLIST_EMPTY(&s_mgr_ctx.pending_list)) {
            esp_ble_conn_mgr_unlock();
            ESP_LOGW(TAG, "Connection attempt already in progress, skip (only one pending allowed)");
            return ESP_ERR_INVALID_STATE;
        }
        esp_ble_conn_mgr_unlock();
    }

    /* Scanning must be stopped before a connection can be initiated. */
    rc = ble_gap_disc_cancel();
    if (rc && rc != BLE_HS_EALREADY) {
        ESP_LOGW(TAG, "Failed to cancel scan; rc=%d", rc);
    }

    xSemaphoreTake(s_mgr_ctx.connect_lock, portMAX_DELAY);
    rc = esp_ble_conn_pending_add(addr, attempt_id);
    if (rc != ESP_OK) {
        xSemaphoreGive(s_mgr_ctx.connect_lock);
        ESP_LOGW(TAG, "Failed to add pending connect context");
        esp_ble_conn_post_connect_failed(addr, rc, attempt_id);
        return rc;
    }

    ble_gap_event_fn *cb = attempt_id ? esp_ble_conn_tracked_gap_event : esp_ble_conn_gap_event;
    void *cb_arg = attempt_id ? (void *)(uintptr_t)attempt_id : s_conn_session;
#if BLE_CONN_MGR_NIMBLE_USE_EXT_GAP
    /* Default peripheral extended adv uses 1M primary + 2M AUX. A 1M-only
     * initiator never sends AUX_CONNECT_REQ on that secondary PHY. */
    rc = ble_gap_ext_connect(s_conn_session->own_addr_type, addr, duration_ms,
                             BLE_GAP_LE_PHY_1M_MASK | BLE_GAP_LE_PHY_2M_MASK,
                             &conn_params, &conn_params, NULL,
                             cb, cb_arg);
#else
    rc = ble_gap_connect(s_conn_session->own_addr_type, addr, duration_ms, &conn_params, cb, cb_arg);
#endif
    if (rc) {
        esp_ble_conn_pending_take(attempt_id, NULL);
    }
    xSemaphoreGive(s_mgr_ctx.connect_lock);
    if (rc) {
        ESP_LOGE(TAG, "Error: Failed to connect to device; addr_type=%d, addr="MACSTR", rc=%d", addr->type, MAC2STR(addr->val), rc);
        esp_ble_conn_post_connect_failed(addr, rc, attempt_id);
        return ESP_FAIL;
    }

    return ESP_OK;
}

#if BLE_CONN_MGR_NIMBLE_USE_EXT_GAP
static void esp_ble_conn_should_connect(const struct ble_gap_ext_disc_desc *ed, int32_t duration_ms)
{
    bool connectable;

    if (ed->props & BLE_HCI_ADV_LEGACY_MASK) {
        connectable = (ed->legacy_event_type == BLE_HCI_ADV_RPT_EVTYPE_ADV_IND ||
                       ed->legacy_event_type == BLE_HCI_ADV_RPT_EVTYPE_DIR_IND);
    } else {
        connectable = (ed->props & BLE_HCI_ADV_CONN_MASK) != 0;
    }

    if (!connectable) {
        ESP_LOGE(TAG, "The device has to be advertising connectability");
        return;
    }

    (void)esp_ble_conn_do_connect(&ed->addr, duration_ms, 0);
}
#else
static void esp_ble_conn_should_connect_from_disc(const struct ble_gap_disc_desc *disc, int32_t duration_ms)
{
    if (disc->event_type != BLE_HCI_ADV_RPT_EVTYPE_ADV_IND &&
            disc->event_type != BLE_HCI_ADV_RPT_EVTYPE_DIR_IND) {
        ESP_LOGE(TAG, "The device has to be advertising connectability");
        return;
    }

    (void)esp_ble_conn_do_connect(&disc->addr, duration_ms, 0);
}
#endif

static esp_err_t esp_ble_conn_on_complete(esp_ble_conn_session_t *conn_session, uint16_t conn_handle, uint16_t attr_handle, struct os_mbuf *om)
{
    esp_err_t rc = ESP_OK;

    uint8_t *data_buf = NULL;
    uint16_t data_len = 0;

    svc_uuid_t *svc = NULL;
    chr_uuid_t *chr = NULL;
    ble_uuid_any_t chr_uuid = {0};
    bool chr_found = false;

    if (!esp_ble_conn_gatt_lock()) {
        return ESP_ERR_TIMEOUT;
    }
    SLIST_FOREACH(svc, &conn_session->uuid_list, next) {
        if (svc->conn_handle != conn_handle) {
            continue;
        }
        chr = esp_ble_conn_chr_uuid_find(svc, attr_handle, &chr);
        if (chr) {
            chr_uuid = chr->chr.uuid;
            chr_found = true;
            break;
        }
    }
    esp_ble_conn_gatt_unlock();

    if (!chr_found) {
        ESP_LOGE(TAG, "Incorrect attr_handle %d", attr_handle);
        return ESP_ERR_INVALID_ARG;
    }

    /* Save the length of entire data */
    data_len = OS_MBUF_PKTLEN(om);
    data_buf = calloc(1, data_len);
    if (data_buf == NULL) {
        ESP_LOGE(TAG, "Error allocating memory for characteristic value");
        return BLE_ATT_ERR_INSUFFICIENT_RES;
    }

    rc = ble_hs_mbuf_to_flat(om, data_buf, data_len, &data_len);
    if (rc != 0) {
        ESP_LOGE(TAG, "Error getting data from memory buffers");
        free(data_buf);
        return BLE_ATT_ERR_UNLIKELY;
    }

    rc = esp_ble_conn_on_gatts_attr_value_set(conn_handle, attr_handle,
                                               &chr_uuid.u, data_len, data_buf);
    if (rc != ESP_OK) {
        free(data_buf);
    }
    return rc;
}

static esp_err_t esp_ble_conn_on_write(uint16_t conn_handle,
                 const struct ble_gatt_error *error,
                 struct ble_gatt_attr *attr,
                 void *arg)
{
    esp_ble_conn_link_t *link = esp_ble_conn_link_find_by_handle(conn_handle);
    (void)arg;

    ESP_LOGD(TAG, "Write complete; status=%d conn_handle=%d attr_handle=%d\n",
                error->status, conn_handle, attr->handle);
    if (error->status) {
        ESP_LOGW(TAG, "GATT write failed; status=%d conn_handle=%d attr_handle=%d",
                 error->status, conn_handle, attr->handle);
    }
    if (link) {
        link->last_write_rc = error->status ? ESP_FAIL : ESP_OK;
        if (link->semaphore) {
            xSemaphoreGive(link->semaphore);
        }
    }
    if (link) {
        esp_ble_conn_link_unref(link);
    }

    return ESP_OK;
}

static esp_err_t esp_ble_conn_on_read(uint16_t conn_handle,
                 const struct ble_gatt_error *error,
                 struct ble_gatt_attr *attr,
                 void *arg)
{
    esp_ble_conn_link_t *link = esp_ble_conn_link_find_by_handle(conn_handle);
    esp_ble_conn_session_t *conn_session = s_conn_session;
    esp_err_t on_complete_rc = ESP_OK;
    (void)arg;

    switch (error->status) {
        case ESP_OK:
            ESP_LOGD(TAG, "characteristic read; conn_handle=%d "
                        "attr_handle=%d len=%d value=", conn_handle,
                        attr->handle, OS_MBUF_PKTLEN(attr->om));

            on_complete_rc = esp_ble_conn_on_complete(conn_session, conn_handle, attr->handle, attr->om);
            if (link) {
                link->last_read_rc = on_complete_rc;
            }
            if (on_complete_rc != ESP_OK) {
                ESP_LOGE(TAG, "read completion failed; conn_handle=%d attr_handle=%d rc=%d",
                         conn_handle, attr->handle, on_complete_rc);
            }
            if (link && link->semaphore) {
                xSemaphoreGive(link->semaphore);
            }
            break;

        case BLE_HS_EDONE:
            ESP_LOGD(TAG, "characteristic read complete\n");
            if (link) {
                link->last_read_rc = ESP_OK;
            }
            if (link && link->semaphore) {
                xSemaphoreGive(link->semaphore);
            }
            break;

        default:
            ESP_LOGE(TAG, "Error reading characteristic; status=%d conn_handle=%d", error->status, conn_handle);
            if (link) {
                link->last_read_rc = ESP_FAIL;
            }
            if (link && link->semaphore) {
                xSemaphoreGive(link->semaphore);
            }
            break;
    }
    if (link) {
        esp_ble_conn_link_unref(link);
    }

    return ESP_OK;
}

/* Claim only this attempt. Zero is reserved for legacy, untracked callbacks. */
static bool esp_ble_conn_pending_take(uint32_t attempt_id, ble_addr_t *addr)
{
    if (!esp_ble_conn_mgr_lock()) {
        return false;
    }
    esp_ble_conn_pending_t *pending = SLIST_FIRST(&s_mgr_ctx.pending_list);
    if (!pending || pending->attempt_id != attempt_id) {
        esp_ble_conn_mgr_unlock();
        return false;
    }
    SLIST_REMOVE_HEAD(&s_mgr_ctx.pending_list, next);
    esp_ble_conn_mgr_unlock();
    if (addr) {
        addr->type = pending->peer_addr_type;
        memcpy(addr->val, pending->peer_addr, sizeof(addr->val));
    }
    free(pending);
    return true;
}

static bool esp_ble_conn_on_outgoing_connect_failed(uint32_t attempt_id, ble_addr_t *addr)
{
    bool pending_removed = esp_ble_conn_pending_take(attempt_id, addr);
    if (pending_removed && s_connect_cancelling) {
        s_connect_cancelling = false;
        if (s_connect_cancel_sem) {
            xSemaphoreGive(s_connect_cancel_sem);
        }
    }
    return pending_removed;
}
#endif

static esp_err_t esp_ble_conn_event_send(esp_ble_conn_session_t *conn_session, esp_ble_conn_event_t event, void *data, size_t data_len, void *handle)
{
    esp_ble_conn_event_ctx_t framework_event = {
        .event = event,
        .data = data,
        .data_len = data_len,
        .handle = handle,
    };

    BaseType_t ret = xQueueSend(conn_session->queue, &framework_event, 0);

    return ((ret == pdTRUE) ? ESP_OK : ESP_FAIL);
}

static esp_ble_conn_character_t *esp_ble_conn_find_character_with_uuid(const ble_uuid_t *ble_uuid)
{
    svc_uuid_t *svc_uuid = NULL;
    esp_ble_conn_character_t *found = NULL;
    uint8_t type = 0;
    esp_ble_conn_uuid_t uuid;

    switch (ble_uuid->type) {
        case BLE_UUID_TYPE_16:
            type = BLE_CONN_UUID_TYPE_16;
            uuid.uuid16 = BLE_UUID16(ble_uuid)->value;
            break;
        case BLE_UUID_TYPE_32:
            type = BLE_CONN_UUID_TYPE_32;
            uuid.uuid32 = BLE_UUID32(ble_uuid)->value;
            break;
        case BLE_UUID_TYPE_128:
            type = BLE_CONN_UUID_TYPE_128;
            memcpy(uuid.uuid128, BLE_UUID128(ble_uuid)->value, BLE_UUID128_VAL_LEN);
            break;
        default:
            break;
    }

    if (!esp_ble_conn_gatt_lock()) {
        return NULL;
    }
    SLIST_FOREACH(svc_uuid, &s_conn_session->uuid_list, next) {
        if (svc_uuid->conn_handle != BLE_CONN_HANDLE_INVALID) {
            continue;
        }
        for (int i = 0; i < svc_uuid->svc.nu_lookup_count; i ++) {
            if (BLE_UUID_CMP(type, svc_uuid->svc.nu_lookup[i].uuid, uuid)) {
                found = &svc_uuid->svc.nu_lookup[i];
                goto done;
            }
        }
    }

done:
    esp_ble_conn_gatt_unlock();
    return found;
}

static esp_ble_conn_character_t *esp_ble_conn_find_character_with_handle(uint16_t attr_handle)
{
    svc_uuid_t *svc_uuid = NULL;
    esp_ble_conn_character_t *found = NULL;

    if (!s_conn_session || attr_handle == 0 || !esp_ble_conn_gatt_lock()) {
        return NULL;
    }

    SLIST_FOREACH(svc_uuid, &s_conn_session->uuid_list, next) {
        if (svc_uuid->conn_handle != BLE_CONN_HANDLE_INVALID || !svc_uuid->chr_handles) {
            continue;
        }
        for (int i = 0; i < svc_uuid->svc.nu_lookup_count; i++) {
            if (svc_uuid->chr_handles[i] == attr_handle) {
                found = &svc_uuid->svc.nu_lookup[i];
                goto done;
            }
        }
    }

done:
    esp_ble_conn_gatt_unlock();
    return found;
}

static size_t esp_ble_conn_svc_list_count(void)
{
    size_t n = 0;
    svc_uuid_t *svc_uuid = NULL;

    if (!s_conn_session) {
        return 0;
    }

    SLIST_FOREACH(svc_uuid, &s_conn_session->uuid_list, next) {
        if (svc_uuid->conn_handle == BLE_CONN_HANDLE_INVALID) {
            n++;
        }
    }

    return n;
}

static svc_uuid_t *esp_ble_conn_svc_at_from_oldest(size_t index)
{
    size_t n;
    size_t from_head;
    size_t i = 0;
    svc_uuid_t *svc_uuid = NULL;

    n = esp_ble_conn_svc_list_count();
    if (index >= n) {
        return NULL;
    }

    from_head = n - 1 - index;
    SLIST_FOREACH(svc_uuid, &s_conn_session->uuid_list, next) {
        if (svc_uuid->conn_handle != BLE_CONN_HANDLE_INVALID) {
            continue;
        }
        if (i == from_head) {
            return svc_uuid;
        }
        i++;
    }

    return NULL;
}

static void esp_ble_conn_chr_set_handle(esp_ble_conn_character_t *chr, uint16_t attr_handle)
{
    svc_uuid_t *svc_uuid = NULL;

    if (!chr || !s_conn_session) {
        return;
    }

    SLIST_FOREACH(svc_uuid, &s_conn_session->uuid_list, next) {
        if (svc_uuid->conn_handle != BLE_CONN_HANDLE_INVALID ||
                !svc_uuid->svc.nu_lookup || !svc_uuid->chr_handles) {
            continue;
        }
        if (chr >= svc_uuid->svc.nu_lookup &&
                chr < svc_uuid->svc.nu_lookup + svc_uuid->svc.nu_lookup_count) {
            svc_uuid->chr_handles[(int)(chr - svc_uuid->svc.nu_lookup)] = attr_handle;
            return;
        }
    }
}

static attr_mbuf_t *esp_ble_conn_find_attr_with_uuid(uint16_t conn_handle, uint8_t type,
                                                     esp_ble_conn_uuid_t uuid)
{
    attr_mbuf_t *attr_mbuf = NULL;

    SLIST_FOREACH(attr_mbuf, &s_conn_session->mbuf_list, next) {
        if (!attr_mbuf || attr_mbuf->conn_handle != conn_handle) {
            continue;
        }

        if (attr_mbuf->conn_handle == conn_handle &&
                (BLE_UUID_CMP(type, attr_mbuf->uuid, uuid))) {
            return attr_mbuf;
        }
    }

    return NULL;
}

static attr_mbuf_t *esp_ble_conn_find_attr_with_handle(uint16_t conn_handle, uint16_t attr_handle)
{
    attr_mbuf_t *attr_mbuf = NULL;

    SLIST_FOREACH(attr_mbuf, &s_conn_session->mbuf_list, next) {
        if (attr_mbuf && attr_mbuf->conn_handle == conn_handle &&
                attr_mbuf->attr_handle == attr_handle) {
            return attr_mbuf;
        }
    }

    return NULL;
}

static esp_err_t esp_ble_conn_on_gatts_attr_value_set(uint16_t conn_handle, uint16_t attr_handle,
                                                       const ble_uuid_t *ble_uuid, uint16_t outlen, uint8_t *outbuf)
{
    attr_mbuf_t *attr_mbuf = NULL;
    esp_ble_conn_link_t *link = NULL;
    uint8_t type = 0;
    esp_ble_conn_uuid_t uuid = {0};

    if (!s_conn_session || !ble_uuid || !esp_ble_conn_gatt_lock()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (conn_handle != BLE_CONN_HANDLE_INVALID) {
        link = esp_ble_conn_link_find_by_handle(conn_handle);
        if (!link) {
            esp_ble_conn_gatt_unlock();
            return ESP_ERR_INVALID_STATE;
        }
        esp_ble_conn_link_unref(link);
    }
    attr_mbuf = esp_ble_conn_find_attr_with_handle(conn_handle, attr_handle);

    switch (ble_uuid->type) {
        case BLE_UUID_TYPE_16:
            type = BLE_CONN_UUID_TYPE_16;
            uuid.uuid16 = BLE_UUID16(ble_uuid)->value;
            break;
        case BLE_UUID_TYPE_32:
            type = BLE_CONN_UUID_TYPE_32;
            uuid.uuid32 = BLE_UUID32(ble_uuid)->value;
            break;
        case BLE_UUID_TYPE_128:
            type = BLE_CONN_UUID_TYPE_128;
            memcpy(uuid.uuid128, BLE_UUID128(ble_uuid)->value, BLE_UUID128_VAL_LEN);
            break;
        default:
            esp_ble_conn_gatt_unlock();
            return ESP_ERR_INVALID_ARG;
    }

    if (!attr_mbuf) {
        attr_mbuf = calloc(1, sizeof(attr_mbuf_t));
        if (!attr_mbuf) {
            ESP_LOGE(TAG, "Failed to allocate memory for storing outbuf and outlen");
            esp_ble_conn_gatt_unlock();
            return ESP_ERR_NO_MEM;
        }
        SLIST_INSERT_HEAD(&s_conn_session->mbuf_list, attr_mbuf, next);
        attr_mbuf->conn_handle = conn_handle;
        attr_mbuf->attr_handle = attr_handle;
        attr_mbuf->type = type;
        memcpy(&attr_mbuf->uuid, &uuid, sizeof(uuid));
    } else {
        if (attr_mbuf->outbuf) {
            free(attr_mbuf->outbuf);
            attr_mbuf->outbuf = NULL;
        }
        /* A peer may re-enumerate and reuse a handle for another characteristic. */
        attr_mbuf->type = type;
        memcpy(&attr_mbuf->uuid, &uuid, sizeof(uuid));
    }

    attr_mbuf->outbuf = outbuf;
    attr_mbuf->outlen = outlen;

    esp_ble_conn_gatt_unlock();
    return ESP_OK;
}

static esp_err_t esp_ble_conn_on_gatts_attr_value_get(uint16_t conn_handle, uint16_t attr_handle,
                                                       uint16_t *outlen, uint8_t **outbuf)
{
    attr_mbuf_t *attr_mbuf = NULL;

    if (!outlen || !outbuf || !esp_ble_conn_gatt_lock()) {
        return ESP_ERR_INVALID_ARG;
    }
    attr_mbuf = esp_ble_conn_find_attr_with_handle(conn_handle, attr_handle);

    if (!attr_mbuf) {
        ESP_LOGE(TAG, "Outbuf with handle %d not found", attr_handle);
        esp_ble_conn_gatt_unlock();
        return ESP_ERR_NOT_FOUND;
    }

    *outbuf = attr_mbuf->outbuf;
    *outlen = attr_mbuf->outlen;

    esp_ble_conn_gatt_unlock();
    return ESP_OK;
}

/* PAwR owns the set even when the AP temporarily disables extended advertising
 * for an ACL. Automatic advertising restarts would reconfigure the live train. */
static bool esp_ble_conn_pawr_owns_instance(esp_ble_conn_session_t *conn_session)
{
#if defined(CONFIG_BLE_CONN_MGR_PERIODIC_ADV_WITH_RESP) && BLE_CONN_MGR_NIMBLE_USE_EXT_GAP
    return conn_session && conn_session->pawr_params_set;
#else
    (void)conn_session;
    return false;
#endif
}

/* A peripheral holding a periodic sync (PAST/PAwR) must not connectable-
 * advertise: on a single radio that starves sync reception, so the AP's
 * PAwR AUX_CONNECT_REQ never reaches the peer. Handle 0 is a valid sync
 * handle, so occupancy is tracked with a separate flag. */
static bool esp_ble_conn_periodic_sync_held(esp_ble_conn_session_t *conn_session)
{
#if BLE_CONN_MGR_NIMBLE_USE_EXT_GAP && \
    (defined(CONFIG_BLE_CONN_MGR_PERIODIC_SYNC) || defined(CONFIG_BLE_CONN_MGR_PERIODIC_SYNC_TRANSFER))
    return conn_session && conn_session->periodic_sync_active;
#else
    (void)conn_session;
    return false;
#endif
}

#if BLE_CONN_MGR_NIMBLE_USE_EXT_GAP && defined(CONFIG_BLE_CONN_MGR_EXTENDED_ADV) && defined(CONFIG_BLE_CONN_MGR_PERIODIC_ADV)
static esp_err_t esp_ble_conn_periodic_advertise(esp_ble_conn_session_t *conn_session)
{
    esp_err_t rc = ESP_OK;

    struct ble_gap_periodic_adv_params adv_params;
    struct os_mbuf *data = NULL;

    memset(&adv_params, 0, sizeof(adv_params));
#if defined(CONFIG_BLE_CONN_MGR_PERIODIC_ADV_WITH_RESP)
    if (conn_session->pawr_params_set) {
        adv_params.include_tx_power = conn_session->pawr_params.include_tx_power ? 1 : 0;
        adv_params.itvl_min = conn_session->pawr_params.itvl_min;
        adv_params.itvl_max = conn_session->pawr_params.itvl_max;
        adv_params.num_subevents = conn_session->pawr_params.num_subevents;
        adv_params.subevent_interval = conn_session->pawr_params.subevent_interval;
        adv_params.response_slot_delay = conn_session->pawr_params.response_slot_delay;
        adv_params.response_slot_spacing = conn_session->pawr_params.response_slot_spacing;
        adv_params.num_response_slots = conn_session->pawr_params.num_response_slots;
    } else {
        adv_params.include_tx_power = (CONFIG_BLE_CONN_MGR_PERIODIC_ADV_CAP & BIT(0));
        adv_params.itvl_min = 160;
        adv_params.itvl_max = 240;
    }
#else
    adv_params.include_tx_power = (CONFIG_BLE_CONN_MGR_PERIODIC_ADV_CAP & BIT(0));
    adv_params.itvl_min = 160;
    adv_params.itvl_max = 240;
#endif

    rc = ble_gap_periodic_adv_configure(conn_session->ext_adv_handle, &adv_params);
    if (rc) {
        ESP_LOGE(TAG, "Configure periodic advertising error; rc=%d", rc);
        return ESP_FAIL;
    }

    if (conn_session->per_adv_data_buf) {
        data = os_msys_get_pkthdr(conn_session->per_adv_data_len, 0);
        if (!data) {
            ESP_LOGE(TAG, "Allocate memory for periodic adv data error!");
            return ESP_ERR_NO_MEM;
        }

        rc = os_mbuf_append(data, conn_session->per_adv_data_buf, conn_session->per_adv_data_len);
        if (rc) {
            ESP_LOGE(TAG, "Append periodic adv data onto a mbuf error; rc=%d", rc);
            os_mbuf_free_chain(data);
            return ESP_FAIL;
        }

#if MYNEWT_VAL(BLE_PERIODIC_ADV_ENH)
        rc = ble_gap_periodic_adv_set_data(conn_session->ext_adv_handle, data, NULL);
#else
        rc = ble_gap_periodic_adv_set_data(conn_session->ext_adv_handle, data);
#endif
        if (rc != 0) {
            ESP_LOGE(TAG, "Setting periodic adv data error; rc = %d", rc);
            return ESP_FAIL;
        }
    }

#if MYNEWT_VAL(BLE_PERIODIC_ADV_ENH)
    {
        struct ble_gap_periodic_adv_start_params start_params;
        memset(&start_params, 0, sizeof(start_params));
        rc = ble_gap_periodic_adv_start(conn_session->ext_adv_handle, &start_params);
    }
#else
    rc = ble_gap_periodic_adv_start(conn_session->ext_adv_handle);
#endif
    if (rc) {
        ESP_LOGE(TAG, "Start periodic advertising error; rc=%d", rc);
        return ESP_FAIL;
    }

    ESP_LOGD(TAG, "Instance %u started (periodic)", conn_session->ext_adv_handle);
    return ESP_OK;
}
#endif

#if BLE_CONN_MGR_NIMBLE_USE_EXT_GAP
static esp_err_t esp_ble_conn_ext_advertise(esp_ble_conn_session_t *conn_session, bool start_periodic)
{
    esp_err_t rc = ESP_OK;

    struct ble_gap_ext_adv_params adv_params;
    struct ble_hs_adv_fields fields;
    ble_addr_t addr;
    struct os_mbuf *data = NULL;

    /* Use advertising parameters from conn_session (defaults set in esp_ble_conn_init, overridable via esp_ble_conn_adv_params_set) */
    memset(&adv_params, 0, sizeof(adv_params));
#if defined(CONFIG_BLE_CONN_MGR_EXTENDED_ADV)
    {
        uint16_t ev_props = conn_session->adv_params_cfg.adv_event_properties;
        uint8_t cap = ev_props ? (uint8_t)ev_props : conn_session->adv_params_cfg.ext_adv_cap;
        if (!conn_session->adv_params_set && cap == 0) {
            /* Keep legacy default behavior: connectable + scannable, legacy PDU. */
            cap = BIT(0) | BIT(1) | BIT(4);
        }
        adv_params.connectable = !!(cap & BIT(0));
        adv_params.scannable = !!(cap & BIT(1));
        adv_params.directed = !!(cap & BIT(2));
        adv_params.high_duty_directed = !!(cap & BIT(3));
        adv_params.legacy_pdu = !!(cap & BIT(4));
        adv_params.anonymous = !!(cap & BIT(5));
        adv_params.include_tx_power = !!(cap & BIT(6));
        adv_params.scan_req_notif = conn_session->adv_params_cfg.scan_req_notif ? 1 :
                                    (cap & BIT(7)) ? 1 : 0;
    }
#else
    if (!conn_session->adv_params_set) {
        adv_params.connectable = true;
        adv_params.scannable = true;
        adv_params.legacy_pdu = true;
        adv_params.itvl_min = 0x100;
        adv_params.itvl_max = 0x100;
    } else {
        switch (conn_session->adv_params_cfg.conn_mode) {
        case ESP_BLE_CONN_ADV_CONN_MODE_NON:
            adv_params.connectable = false;
            adv_params.scannable =
                (conn_session->adv_params_cfg.disc_mode != ESP_BLE_CONN_ADV_DISC_MODE_NON);
            adv_params.legacy_pdu = true;
            break;
        case ESP_BLE_CONN_ADV_CONN_MODE_DIR:
            adv_params.connectable = true;
            adv_params.scannable = false;
            adv_params.directed = true;
            adv_params.legacy_pdu = true;
            adv_params.peer.type = conn_session->adv_params_cfg.peer_addr_type;
            memcpy(adv_params.peer.val, conn_session->adv_params_cfg.peer_addr, 6);
            break;
        default:
            adv_params.connectable = true;
            adv_params.scannable = true;
            adv_params.legacy_pdu = true;
            break;
        }
        adv_params.itvl_min = conn_session->adv_params_cfg.itvl_min ? conn_session->adv_params_cfg.itvl_min : 0x100;
        adv_params.itvl_max = conn_session->adv_params_cfg.itvl_max ? conn_session->adv_params_cfg.itvl_max : 0x100;
    }
#endif
    adv_params.own_addr_type = conn_session->adv_params_cfg.own_addr_type;
    adv_params.primary_phy = conn_session->adv_params_cfg.primary_phy ?
                             conn_session->adv_params_cfg.primary_phy : BLE_HCI_LE_PHY_1M;
    adv_params.secondary_phy = conn_session->adv_params_cfg.secondary_phy ?
                               conn_session->adv_params_cfg.secondary_phy : BLE_HCI_LE_PHY_1M;
    adv_params.sid = conn_session->adv_params_cfg.sid;
#if defined(CONFIG_BLE_CONN_MGR_EXTENDED_ADV)
    if (conn_session->adv_params_cfg.itvl_min) {
        adv_params.itvl_min = conn_session->adv_params_cfg.itvl_min;
    }
    if (conn_session->adv_params_cfg.itvl_max) {
        adv_params.itvl_max = conn_session->adv_params_cfg.itvl_max;
    }
#endif
    adv_params.channel_map = conn_session->adv_params_cfg.channel_map;
    adv_params.filter_policy = conn_session->adv_params_cfg.filter_policy;
    if (conn_session->adv_params_cfg.tx_power != 127) {
        adv_params.tx_power = conn_session->adv_params_cfg.tx_power;
    }
    /* Set peer address when doing directed advertising (peer_addr_type may be BLE_ADDR_PUBLIC=0) */
    if (adv_params.directed) {
        adv_params.peer.type = conn_session->adv_params_cfg.peer_addr_type;
        memcpy(adv_params.peer.val, conn_session->adv_params_cfg.peer_addr, 6);
    }

    /* configure instance */
    rc = ble_gap_ext_adv_configure(conn_session->ext_adv_handle, &adv_params, NULL,
                                   esp_ble_conn_gap_event, conn_session);
    if (rc == BLE_HS_EBUSY) {
        /* The instance is still enabled, which ble_gap_ext_adv_configure()
           refuses to reprogram. Stop it and take one more run: returning here
           leaves the instance advertising with the previous parameters, which
           is harder to notice than a failure to advertise at all.

           Only disable the instance once it is known to be enabled. A PAwR
           train shares this instance, and toggling its enable state under a
           configured periodic train upsets the controller's subevent
           scheduler. */
        int stop_rc = ble_gap_ext_adv_stop(conn_session->ext_adv_handle);
        /* EALREADY means the set ended between the two calls (a connection, or
           duration expiry). The disable was still sent, so the retry is valid. */
        if (stop_rc != 0 && stop_rc != BLE_HS_EALREADY) {
            ESP_LOGE(TAG, "Stop extended advertising instance for reconfigure error; rc=%d", stop_rc);
            return ESP_FAIL;
        }
        rc = ble_gap_ext_adv_configure(conn_session->ext_adv_handle, &adv_params, NULL,
                                       esp_ble_conn_gap_event, conn_session);
    }
    if (rc) {
        ESP_LOGE(TAG, "Configure extended advertising instance error; rc=%d", rc);
        return ESP_FAIL;
    }

    /* set address for instance according to own_addr_type */
    if (conn_session->adv_params_cfg.own_addr_type == ESP_BLE_CONN_ADDR_RANDOM) {
        /* generate and set random (NRPA) address */
        rc = ble_hs_id_gen_rnd(1, &addr);
        if (rc) {
            ESP_LOGE(TAG, "Generate random address error; rc=%d", rc);
            return ESP_FAIL;
        }
        rc = ble_gap_ext_adv_set_addr(conn_session->ext_adv_handle, &addr);
        if (rc) {
            ESP_LOGE(TAG, "Set address for advertising instance error; rc=%d", rc);
            return ESP_FAIL;
        }
    }

    memset(&fields, 0, sizeof(fields));
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
#if !defined(CONFIG_BLE_CONN_MGR_EXTENDED_ADV)
    fields.tx_pwr_lvl_is_present = 1;
    fields.tx_pwr_lvl = BLE_HS_ADV_TX_PWR_LVL_AUTO;
#endif
    fields.name = (const uint8_t *)ble_svc_gap_device_name();
    if (fields.name) {
        fields.name_len = strlen((const char *)fields.name);
        fields.name_is_complete = 1;
    }

    ble_uuid16_t adv_uuid16;
    ble_uuid128_t adv_uuid128;
    if (!conn_session->adv_data_buf && conn_session->adv_data_auto_include_uuid) {
        if (conn_session->adv_data_auto_uuid_type == 0 ||
                conn_session->adv_data_auto_uuid_type == BLE_CONN_UUID_TYPE_16) {
            adv_uuid16 = (ble_uuid16_t)BLE_UUID16_INIT(conn_session->adv_data_auto_uuid16);
            fields.uuids16 = &adv_uuid16;
            fields.num_uuids16 = 1;
            fields.uuids16_is_complete = 1;
        } else if (conn_session->adv_data_auto_uuid_type == BLE_CONN_UUID_TYPE_128) {
            memset(&adv_uuid128, 0, sizeof(adv_uuid128));
            adv_uuid128.u.type = BLE_UUID_TYPE_128;
            memcpy(adv_uuid128.value, conn_session->adv_data_auto_uuid128,
                   sizeof(adv_uuid128.value));
            fields.uuids128 = &adv_uuid128;
            fields.num_uuids128 = 1;
            fields.uuids128_is_complete = 1;
        }
    }

    if (conn_session->adv_data_buf) {
        data = os_msys_get_pkthdr(conn_session->adv_data_len, 0);
        if (!data) {
            ESP_LOGE(TAG, "Allocate memory for ext adv data error!");
            return ESP_ERR_NO_MEM;
        }

        rc = os_mbuf_append(data, conn_session->adv_data_buf, conn_session->adv_data_len);
        if (rc){
            ESP_LOGE(TAG, "Append ext adv data onto a mbuf error; rc=%d", rc);
            os_mbuf_free_chain(data);
            return ESP_FAIL;
        }
    } else {
        data = os_msys_get_pkthdr(BLE_HCI_MAX_ADV_DATA_LEN, 0);
        if (!data) {
            ESP_LOGE(TAG, "Allocate memory for ext adv data error!");
            return ESP_ERR_NO_MEM;
        }

        rc = ble_hs_adv_set_fields_mbuf(&fields, data);
        if (rc != 0) {
            ESP_LOGE(TAG, "Setting ext adv data error; rc = %d", rc);
            os_mbuf_free_chain(data);
            return ESP_FAIL;
        }
    }

    /* Extended scannable non-legacy: AD must not be on AUX_ADV_IND (NimBLE rejects set_data); use scan response. */
    const bool ext_scannable = adv_params.scannable && !adv_params.legacy_pdu;
#if defined(CONFIG_BLE_CONN_MGR_EXTENDED_ADV)
    if (ext_scannable && conn_session->adv_rsp_data_buf) {
        if (conn_session->adv_data_buf) {
            ESP_LOGW(TAG, "Ext scannable non-legacy: use scan response payload; ignore ext adv payload");
        }
        os_mbuf_free_chain(data);
        data = os_msys_get_pkthdr(conn_session->adv_rsp_data_len, 0);
        if (!data) {
            ESP_LOGE(TAG, "Allocate memory for ext adv rsp data error!");
            return ESP_ERR_NO_MEM;
        }
        rc = os_mbuf_append(data, conn_session->adv_rsp_data_buf, conn_session->adv_rsp_data_len);
        if (rc) {
            ESP_LOGE(TAG, "Append ext adv rsp onto primary mbuf error; rc=%d", rc);
            os_mbuf_free_chain(data);
            return ESP_FAIL;
        }
    }
#endif

    if (ext_scannable) {
        rc = ble_gap_ext_adv_rsp_set_data(conn_session->ext_adv_handle, data);
        if (rc != 0) {
            ESP_LOGE(TAG, "Error in setting ext adv rsp data; rc = %d", rc);
            return ESP_FAIL;
        }
    } else {
        rc = ble_gap_ext_adv_set_data(conn_session->ext_adv_handle, data);
        if (rc != 0) {
            ESP_LOGE(TAG, "Error in setting ext adv data; rc = %d", rc);
            return ESP_FAIL;
        }

        if (adv_params.scannable && conn_session->adv_rsp_data_buf) {
            data = os_msys_get_pkthdr(conn_session->adv_rsp_data_len, 0);
            if (!data) {
                ESP_LOGE(TAG, "Allocate memory for ext adv rsp data error!");
                return ESP_ERR_NO_MEM;
            }

            rc = os_mbuf_append(data, conn_session->adv_rsp_data_buf, conn_session->adv_rsp_data_len);
            if (rc) {
                ESP_LOGE(TAG, "Append ext adv rsp data onto a mbuf error; rc=%d", rc);
                os_mbuf_free_chain(data);
                return ESP_FAIL;
            }

            rc = ble_gap_ext_adv_rsp_set_data(conn_session->ext_adv_handle, data);
            if (rc != 0) {
                ESP_LOGE(TAG, "Error in setting ext adv rsp data; rc = %d", rc);
                return ESP_FAIL;
            }
        }
    }

    rc = ble_gap_ext_adv_start(conn_session->ext_adv_handle, 0, 0);
    if (rc) {
        ESP_LOGE(TAG, "Start ext advertising instance, rc=%d", rc);
        if (rc == BLE_HS_EALREADY) {
            return ESP_ERR_INVALID_STATE;
        }
        return ESP_FAIL;
    }

#if defined(CONFIG_BLE_CONN_MGR_EXTENDED_ADV) && defined(CONFIG_BLE_CONN_MGR_PERIODIC_ADV)
    if (start_periodic && !adv_params.connectable && !adv_params.scannable && !adv_params.legacy_pdu) {
        return esp_ble_conn_periodic_advertise(conn_session);
    }
#else
    (void)start_periodic;
#endif

    ESP_LOGD(TAG, "Instance %u started (extended)", conn_session->ext_adv_handle);
    return ESP_OK;
}
#endif /* BLE_CONN_MGR_NIMBLE_USE_EXT_GAP */

#if !BLE_CONN_MGR_NIMBLE_USE_EXT_GAP
static uint8_t esp_ble_conn_legacy_adv_disc_flags(const esp_ble_conn_session_t *conn_session);
#endif

static esp_err_t esp_ble_conn_advertise(esp_ble_conn_session_t *conn_session)
{
    /* Defense in depth: never start connectable ADV while a periodic sync is
     * held. NimBLE's internal slave 0x3e path can still bypass this; disable
     * CONFIG_BT_NIMBLE_ENABLE_CONN_REATTEMPT on synced peripherals. */
    if (esp_ble_conn_periodic_sync_held(conn_session)) {
        ESP_LOGD(TAG, "Refuse advertise; periodic sync held");
        return ESP_OK;
    }
#if BLE_CONN_MGR_NIMBLE_USE_EXT_GAP
    esp_err_t err = esp_ble_conn_ext_adv_handle_assign(conn_session, conn_session->adv_params_cfg.adv_handle);
    if (err != ESP_OK) {
        return err;
    }
    return esp_ble_conn_ext_advertise(conn_session, true);
#else
    esp_err_t rc = ESP_OK;

    struct ble_gap_adv_params adv_params;
    struct ble_hs_adv_fields fields;

    if (conn_session->adv_data_buf) {
        rc = ble_gap_adv_set_data(conn_session->adv_data_buf, conn_session->adv_data_len);
        if (rc != 0) {
            ESP_LOGE(TAG, "Error in setting advertisement data; rc = %d", rc);
            return ESP_FAIL;
        }
    } else {
        memset(&fields, 0, sizeof(fields));
        fields.flags = esp_ble_conn_legacy_adv_disc_flags(conn_session);
        fields.tx_pwr_lvl_is_present = 1;
        fields.tx_pwr_lvl = BLE_HS_ADV_TX_PWR_LVL_AUTO;

        fields.name = (const uint8_t *)ble_svc_gap_device_name();
        if (fields.name) {
            fields.name_len = strlen((const char *)fields.name);
            fields.name_is_complete = 1;
        }

        rc = ble_gap_adv_set_fields(&fields);
        if (rc != 0) {
            ESP_LOGE(TAG, "error setting advertisement data; rc=%d", rc);
            return ESP_FAIL;
        }
    }

    if (conn_session->adv_rsp_data_buf) {
        rc = ble_gap_adv_rsp_set_data(conn_session->adv_rsp_data_buf, conn_session->adv_rsp_data_len);
        if (rc != 0) {
            ESP_LOGE(TAG, "Error in setting manufacturer; rc = %d", rc);
            return ESP_FAIL;
        }
    }

    memset(&adv_params, 0, sizeof(adv_params));
    if (conn_session->adv_params_set) {
        adv_params.conn_mode = conn_session->adv_params_cfg.conn_mode;
        adv_params.disc_mode = conn_session->adv_params_cfg.disc_mode;
        adv_params.itvl_min = conn_session->adv_params_cfg.itvl_min ? conn_session->adv_params_cfg.itvl_min : 0x100;
        adv_params.itvl_max = conn_session->adv_params_cfg.itvl_max ? conn_session->adv_params_cfg.itvl_max : 0x100;
    } else {
        adv_params.conn_mode = ESP_BLE_CONN_ADV_CONN_MODE_UND;
        adv_params.disc_mode = ESP_BLE_CONN_ADV_DISC_MODE_GEN;
        adv_params.itvl_min = 0x100;
        adv_params.itvl_max = 0x100;
    }

    rc = ble_gap_adv_start(conn_session->own_addr_type, NULL, BLE_HS_FOREVER, &adv_params, esp_ble_conn_gap_event, conn_session);
    if (rc != 0) {
        if (rc == BLE_HS_EDISABLED) {
            ESP_LOGD(TAG, "BLE Host is disabled !!");
            return ESP_FAIL;
        }
        if (rc == BLE_HS_EALREADY) {
            ESP_LOGD(TAG, "Advertising already active");
            return ESP_ERR_INVALID_STATE;
        }
        ESP_LOGE(TAG, "Error enabling advertisement; rc = %d", rc);
        return ESP_FAIL;
    }
    return ESP_OK;
#endif
}

static void esp_ble_conn_resume_advertising_after_gap(esp_ble_conn_session_t *conn_session)
{
    if (!conn_session) {
        return;
    }
#if defined(CONFIG_BLE_CONN_MGR_ROLE_PERIPHERAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
    (void)esp_ble_conn_advertise(conn_session);
#endif
}

static int esp_ble_conn_gap_event(struct ble_gap_event *event, void *arg)
{
    esp_err_t rc = ESP_OK;
    esp_ble_conn_session_t *conn_session = arg;
    struct ble_gap_conn_desc desc = {0};

    if (event == NULL || conn_session == NULL) {
        return 0;
    }

    switch (event->type) {
#if defined(CONFIG_BLE_CONN_MGR_ROLE_CENTRAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
#if BLE_CONN_MGR_NIMBLE_USE_EXT_GAP
        case BLE_GAP_EVENT_EXT_DISC:
            const struct ble_gap_ext_disc_desc *ed = &event->ext_disc;
#if CONFIG_BLE_CONN_MGR_PERIODIC_SYNC
#if BLE_CONN_MGR_EXT_PSI_AUTO_SID >= 0
            if (ed->sid == (uint8_t)BLE_CONN_MGR_EXT_PSI_AUTO_SID) {
                /* One active sync per session; NimBLE returns EALREADY if already synced, EBUSY if create is in flight.
                 * Do not break out of EXT_DISC: apps still need SCAN_RESULT for extended ADV reassembly / filtering. */
                if (!conn_session->periodic_sync_active && !s_periodic_sync_create_pending) {
                    ble_addr_t per_addr;
                    struct ble_gap_periodic_sync_params params;
                    int sync_rc;

                    memcpy(&per_addr, &ed->addr, sizeof(per_addr));
                    memset(&params, 0, sizeof(params));
                    params.skip = 10;
                    params.sync_timeout = 1000;
                    params.reports_disabled = (CONFIG_BLE_CONN_MGR_PERIODIC_SYNC_CAP & BIT(0));
                    sync_rc = ble_gap_periodic_adv_sync_create(&per_addr, ed->sid, &params, esp_ble_conn_gap_event, conn_session);
                    if (sync_rc == 0) {
                        s_periodic_sync_create_pending = true;
                    } else if (sync_rc == BLE_HS_EALREADY || sync_rc == BLE_HS_EBUSY) {
                        ESP_LOGD(TAG, "Periodic adv sync create skipped; rc=%d", sync_rc);
                    } else {
                        ESP_LOGE(TAG, "Performs the Synchronization procedure with periodic advertiser error; rc=%d", sync_rc);
                    }
                }
            }
#endif
#endif
            ESP_LOGD(TAG, "BLE_GAP_EVENT_EXT_DISC");
            esp_ble_conn_scan_result_t *result = (esp_ble_conn_scan_result_t *)calloc(1, sizeof(*result));
            if (!result) {
                ESP_LOGW(TAG, "EXT_DISC: calloc scan result failed");
                break;
            }
            result->addr_type = ed->addr.type;
            memcpy(result->addr, ed->addr.val, sizeof(result->addr));
            result->rssi = ed->rssi;
            result->is_connectable = (ed->props & BLE_HCI_ADV_CONN_MASK) &&
                                     !(ed->props & BLE_HCI_ADV_SCAN_RSP_MASK);
            result->ext_data_status = ed->data_status;
            result->prim_phy = ed->prim_phy;
            result->sec_phy = ed->sec_phy;
            result->sid = ed->sid;
            {
                uint16_t reported_len = ed->length_data;
                if (reported_len != 0 && ed->data == NULL) {
                    ESP_LOGW(TAG, "EXT_DISC: adv payload len=%u but data is NULL; dropping payload", (unsigned)reported_len);
                    reported_len = 0;
                }
                result->adv_data_len = (uint16_t)MIN(reported_len, ESP_BLE_CONN_SCAN_RESULT_ADV_MAX_LEN);
            }
            if (result->adv_data_len != 0) {
                memcpy(result->adv_data, ed->data, result->adv_data_len);
            }
            if (s_mgr_ctx.scan_cb) {
                /* result is valid only for the duration of scan_cb; do not retain pointers after return. */
                if (s_mgr_ctx.scan_cb(result, s_mgr_ctx.scan_cb_arg)) {
                    esp_ble_conn_should_connect(ed, conn_session->auto_connect_timeout_ms);
                }
            } else if (conn_session->remote_name) {
                struct ble_hs_adv_fields fields;
                if (ed->length_data != 0 && ed->data == NULL) {
                    free(result);
                    break;
                }
                rc = ble_hs_adv_parse_fields(&fields, ed->data, ed->length_data);
                if (rc != ESP_OK) {
                    free(result);
                    return 0;
                }
                /* Try to connect to the advertiser if it looks interesting. */
                if (fields.name != NULL && conn_session->remote_name != NULL &&
                    fields.name_len == strlen((const char *)conn_session->remote_name) &&
                    !memcmp(fields.name, conn_session->remote_name, fields.name_len)) {
                    esp_ble_conn_should_connect(ed, conn_session->auto_connect_timeout_ms);
                }
            } else {
                if (esp_event_post(BLE_CONN_MGR_EVENTS, ESP_BLE_CONN_EVENT_SCAN_RESULT, result, sizeof(*result),
                                   portMAX_DELAY) != ESP_OK) {
                    ESP_LOGE(TAG, "Failed to post SCAN_RESULT");
                }
            }
            free(result);
            break;
#else
        case BLE_GAP_EVENT_DISC:
            ESP_LOGD(TAG, "BLE_GAP_EVENT_DISC");
            {
                esp_ble_conn_scan_result_t *result = (esp_ble_conn_scan_result_t *)calloc(1, sizeof(*result));
                if (!result) {
                    ESP_LOGW(TAG, "DISC: calloc scan result failed");
                    break;
                }
                result->addr_type = event->disc.addr.type;
                memcpy(result->addr, event->disc.addr.val, sizeof(result->addr));
                result->rssi = event->disc.rssi;
                result->is_connectable = event->disc.event_type == BLE_HCI_ADV_RPT_EVTYPE_ADV_IND ||
                                         event->disc.event_type == BLE_HCI_ADV_RPT_EVTYPE_DIR_IND;
                result->ext_data_status = ESP_BLE_CONN_SCAN_EXT_STATUS_LEGACY;
                result->prim_phy = 0;
                result->sec_phy = 0;
                result->sid = 0;
                result->adv_data_len = (uint16_t)MIN(event->disc.length_data, ESP_BLE_CONN_SCAN_RESULT_ADV_MAX_LEN);
                if (result->adv_data_len) {
                    memcpy(result->adv_data, event->disc.data, result->adv_data_len);
                }
                if (s_mgr_ctx.scan_cb) {
                    if (s_mgr_ctx.scan_cb(result, s_mgr_ctx.scan_cb_arg)) {
                        esp_ble_conn_should_connect_from_disc(&event->disc, conn_session->auto_connect_timeout_ms);
                    }
                } else if (conn_session->remote_name) {
                    struct ble_hs_adv_fields fields;
                    rc = ble_hs_adv_parse_fields(&fields, event->disc.data, event->disc.length_data);
                    if (rc != ESP_OK) {
                        free(result);
                        return 0;
                    }
                    if (fields.name != NULL && conn_session->remote_name != NULL &&
                        fields.name_len == strlen((const char *)conn_session->remote_name) &&
                        !memcmp(fields.name, conn_session->remote_name, fields.name_len)) {
                        esp_ble_conn_should_connect_from_disc(&event->disc, conn_session->auto_connect_timeout_ms);
                    }
                } else {
                    if (esp_event_post(BLE_CONN_MGR_EVENTS, ESP_BLE_CONN_EVENT_SCAN_RESULT, result, sizeof(*result),
                                       portMAX_DELAY) != ESP_OK) {
                        ESP_LOGE(TAG, "Failed to post SCAN_RESULT");
                    }
                }
                free(result);
            }
            break;
#endif
        case BLE_GAP_EVENT_DISC_COMPLETE:
            break;
        case BLE_GAP_EVENT_NOTIFY_RX:
            ESP_LOGD(TAG, "received %s; conn_handle=%d attr_handle=%d "
                     "attr_len=%d\n",
                     event->notify_rx.indication ?
                     "indication" :
                     "notification",
                     event->notify_rx.conn_handle,
                     event->notify_rx.attr_handle,
                     OS_MBUF_PKTLEN(event->notify_rx.om));
            svc_uuid_t *svc = NULL;
            chr_uuid_t *chr = NULL;
            ble_uuid_any_t notify_uuid = {0};
            bool notify_chr_found = false;

            if (esp_ble_conn_gatt_lock()) {
                SLIST_FOREACH(svc, &conn_session->uuid_list, next) {
                    if (svc->conn_handle != event->notify_rx.conn_handle) {
                        continue;
                    }
                    chr = esp_ble_conn_chr_uuid_find(svc, event->notify_rx.attr_handle, &chr);
                    if (chr) {
                        notify_uuid = chr->chr.uuid;
                        notify_chr_found = true;
                        break;
                    }
                }
                esp_ble_conn_gatt_unlock();
            }

            if (!notify_chr_found) {
                /* Discovery may still be in progress; gatt_session also consumes NOTIFY_RX. */
                ESP_LOGD(TAG, "Unknown attr_handle %d with %s received", event->notify_rx.attr_handle,
                         event->notify_rx.indication ? "indication" : "notification");
            } else {
                esp_ble_conn_data_t conn_data = {
                    .write_conn_id = event->notify_rx.conn_handle,
                };
                /* Save the length of entire data */
                conn_data.data_len = OS_MBUF_PKTLEN(event->notify_rx.om);
                conn_data.data = calloc(1, conn_data.data_len);
                if (conn_data.data == NULL) {
                    ESP_LOGE(TAG, "Error allocating memory for characteristic value");
                    return BLE_ATT_ERR_INSUFFICIENT_RES;
                }

                rc = ble_hs_mbuf_to_flat(event->notify_rx.om, conn_data.data, conn_data.data_len, &conn_data.data_len);
                if (rc != 0) {
                    ESP_LOGE(TAG, "Error getting data from memory buffers");
                    free(conn_data.data);
                    return BLE_ATT_ERR_UNLIKELY;
                }

                conn_data.type = notify_uuid.u.type;
                ble_uuid_flat(&notify_uuid.u, &conn_data.uuid);
                /* esp_event copies the structure, not data. On success the handler owns
                 * conn_data.data and must free it, as documented by esp_ble_conn_data_t. */
                if (esp_event_post(BLE_CONN_MGR_EVENTS, ESP_BLE_CONN_EVENT_DATA_RECEIVE,
                                   &conn_data, sizeof(conn_data), portMAX_DELAY) != ESP_OK) {
                    ESP_LOGE(TAG, "Failed to post DATA_RECEIVE event");
                    free(conn_data.data);
                }
            }
            break;
#endif /* CONFIG_BLE_CONN_MGR_ROLE_CENTRAL || BOTH */
#if BLE_CONN_MGR_NIMBLE_USE_EXT_GAP && \
(defined(CONFIG_BLE_CONN_MGR_PERIODIC_SYNC) || defined(CONFIG_BLE_CONN_MGR_PERIODIC_SYNC_TRANSFER))
        case BLE_GAP_EVENT_PERIODIC_SYNC:
            ESP_LOGD(TAG, "BLE_GAP_EVENT_PERIODIC_SYNC");
#if CONFIG_BLE_CONN_MGR_PERIODIC_SYNC && (BLE_CONN_MGR_EXT_PSI_AUTO_SID >= 0)
            s_periodic_sync_create_pending = false;
#endif
            esp_ble_conn_periodic_sync_t periodic_sync;
            memset(&periodic_sync, 0, sizeof(periodic_sync));
            periodic_sync.status = event->periodic_sync.status;
            if (event->periodic_sync.status != 0) {
                ESP_LOGW(TAG, "Periodic sync establishment failed; status=%u", (unsigned)event->periodic_sync.status);
                conn_session->periodic_sync_handle = 0;
                conn_session->periodic_sync_active = false;
            } else {
                periodic_sync.sync_handle = event->periodic_sync.sync_handle;
                periodic_sync.sid = event->periodic_sync.sid;
                periodic_sync.adv_phy = event->periodic_sync.adv_phy;
                periodic_sync.per_adv_ival = event->periodic_sync.per_adv_ival;
                periodic_sync.adv_clk_accuracy = event->periodic_sync.adv_clk_accuracy;
                memcpy(periodic_sync.adv_addr, event->periodic_sync.adv_addr.val, 6);
                conn_session->periodic_sync_handle = event->periodic_sync.sync_handle;
                conn_session->periodic_sync_active = true;
#if defined(CONFIG_BLE_CONN_MGR_PERIODIC_ADV_WITH_RESP) && MYNEWT_VAL(BLE_PERIODIC_ADV_WITH_RESPONSES)
                periodic_sync.num_subevents = event->periodic_sync.num_subevents;
                periodic_sync.subevent_interval = event->periodic_sync.subevent_interval;
                periodic_sync.response_slot_delay = event->periodic_sync.response_slot_delay;
                periodic_sync.response_slot_spacing = event->periodic_sync.response_slot_spacing;
#endif
            }
            if (esp_event_post(BLE_CONN_MGR_EVENTS, ESP_BLE_CONN_EVENT_PERIODIC_SYNC, &periodic_sync, sizeof(periodic_sync),
                               portMAX_DELAY) != ESP_OK) {
                ESP_LOGE(TAG, "Failed to post PERIODIC_SYNC");
            }
            break;
        case BLE_GAP_EVENT_PERIODIC_REPORT:
            ESP_LOGD(TAG, "BLE_GAP_EVENT_PERIODIC_REPORT");
            {
                uint8_t dl = event->periodic_report.data_length;
                const uint8_t *src = event->periodic_report.data;

                if (dl != 0 && src == NULL) {
                    ESP_LOGW(TAG, "PERIODIC_REPORT: len=%u data=NULL; drop", (unsigned)dl);
                    dl = 0;
                }

                if (dl > ESP_BLE_CONN_PERIODIC_REPORT_DATA_MAX_LEN) {
                    ESP_LOGW(TAG, "PERIODIC_REPORT: len=%u exceeds max=%u; truncate",
                             (unsigned)dl, (unsigned)ESP_BLE_CONN_PERIODIC_REPORT_DATA_MAX_LEN);
                    dl = ESP_BLE_CONN_PERIODIC_REPORT_DATA_MAX_LEN;
                }

                esp_ble_conn_periodic_report_t periodic_report = {0};
                periodic_report.sync_handle = event->periodic_report.sync_handle;
                periodic_report.tx_power = event->periodic_report.tx_power;
                periodic_report.rssi = event->periodic_report.rssi;
                periodic_report.data_status = event->periodic_report.data_status;
                periodic_report.data_length = dl;
                if (dl != 0) {
                    memcpy(periodic_report.data, src, (size_t)dl);
                }
#if defined(CONFIG_BLE_CONN_MGR_PERIODIC_ADV_WITH_RESP) && MYNEWT_VAL(BLE_PERIODIC_ADV_WITH_RESPONSES)
                periodic_report.event_counter = event->periodic_report.event_counter;
                periodic_report.subevent = event->periodic_report.subevent;
#endif
                if (esp_event_post(BLE_CONN_MGR_EVENTS, ESP_BLE_CONN_EVENT_PERIODIC_REPORT, &periodic_report,
                                   sizeof(periodic_report), portMAX_DELAY) != ESP_OK) {
                    ESP_LOGE(TAG, "Failed to post PERIODIC_REPORT");
                }
            }
            break;
        case BLE_GAP_EVENT_PERIODIC_SYNC_LOST:
            ESP_LOGD(TAG, "BLE_GAP_EVENT_PERIODIC_SYNC_LOST");
#if CONFIG_BLE_CONN_MGR_PERIODIC_SYNC && (BLE_CONN_MGR_EXT_PSI_AUTO_SID >= 0)
            s_periodic_sync_create_pending = false;
#endif
            esp_ble_conn_periodic_sync_lost_t periodic_sync_lost;
            memcpy(&periodic_sync_lost, &event->periodic_sync_lost, sizeof(esp_ble_conn_periodic_sync_lost_t));
            conn_session->periodic_sync_handle = 0;
            conn_session->periodic_sync_active = false;
            /* NimBLE has already torn down the sync; ble_gap_periodic_adv_sync_terminate would return ENOTCONN. */
            if (esp_event_post(BLE_CONN_MGR_EVENTS, ESP_BLE_CONN_EVENT_PERIODIC_SYNC_LOST, &periodic_sync_lost,
                               sizeof(esp_ble_conn_periodic_sync_lost_t), portMAX_DELAY) != ESP_OK) {
                ESP_LOGE(TAG, "Failed to post PERIODIC_SYNC_LOST");
            }
            /* Sync acquisition suppresses connectable advertising (a synced
             * peripheral must stay on the periodic train). Losing that train
             * — AP reboot, sync timeout — has to bring advertising back, or
             * the peer stays Unsynchronized and invisible to ACL connect.
             * A PAwR advertiser owns this instance and must not be restarted. */
            if (!esp_ble_conn_pawr_owns_instance(conn_session)) {
                ESP_LOGW(TAG, "Periodic sync lost; restart connectable advertising");
                (void)esp_ble_conn_advertise(conn_session);
            }
            break;
#if defined(CONFIG_BLE_CONN_MGR_PERIODIC_SYNC_TRANSFER) && MYNEWT_VAL(BLE_PERIODIC_ADV_SYNC_TRANSFER)
        case BLE_GAP_EVENT_PERIODIC_TRANSFER:
#if defined(CONFIG_BLE_CONN_MGR_PERIODIC_ADV_WITH_RESP) && MYNEWT_VAL(BLE_PERIODIC_ADV_WITH_RESPONSES)
        /* A PAwR train is handed over with the V2 event, the only one carrying
         * the subevent layout the receiver needs before it can pick a subevent. */
        case BLE_GAP_EVENT_PERIODIC_TRANSFER_V2:
#endif
            ESP_LOGD(TAG, "BLE_GAP_EVENT_PERIODIC_TRANSFER type=%u", event->type);
            {
                esp_ble_conn_periodic_transfer_t transfer;
                memset(&transfer, 0, sizeof(transfer));
                transfer.status = event->periodic_transfer.status;
                transfer.conn_handle = event->periodic_transfer.conn_handle;
                transfer.service_data = event->periodic_transfer.service_data;
                if (event->periodic_transfer.status == 0) {
                    transfer.sync_handle = event->periodic_transfer.sync_handle;
                    transfer.sid = event->periodic_transfer.sid;
                    transfer.adv_phy = event->periodic_transfer.adv_phy;
                    transfer.per_adv_itvl = event->periodic_transfer.per_adv_itvl;
                    transfer.adv_clk_accuracy = event->periodic_transfer.adv_clk_accuracy;
                    memcpy(transfer.adv_addr, event->periodic_transfer.adv_addr.val, 6);
                    conn_session->periodic_sync_handle = event->periodic_transfer.sync_handle;
                    conn_session->periodic_sync_active = true;
#if defined(CONFIG_BLE_CONN_MGR_PERIODIC_ADV_WITH_RESP) && MYNEWT_VAL(BLE_PERIODIC_ADV_WITH_RESPONSES)
                    transfer.num_subevents = event->periodic_transfer.num_subevents;
                    transfer.subevent_interval = event->periodic_transfer.subevent_interval;
                    transfer.response_slot_delay = event->periodic_transfer.response_slot_delay;
                    transfer.response_slot_spacing = event->periodic_transfer.response_slot_spacing;
#endif
                } else {
                    ESP_LOGW(TAG, "Periodic transfer failed; status=%u", (unsigned)event->periodic_transfer.status);
                }
                if (esp_event_post(BLE_CONN_MGR_EVENTS, ESP_BLE_CONN_EVENT_PERIODIC_TRANSFER, &transfer,
                                   sizeof(transfer), portMAX_DELAY) != ESP_OK) {
                    ESP_LOGE(TAG, "Failed to post PERIODIC_TRANSFER");
                }
            }
            break;
#endif
#endif
#if BLE_CONN_MGR_NIMBLE_USE_EXT_GAP && defined(CONFIG_BLE_CONN_MGR_PERIODIC_ADV_WITH_RESP) && \
    MYNEWT_VAL(BLE_PERIODIC_ADV_WITH_RESPONSES)
        case BLE_GAP_EVENT_PER_SUBEV_DATA_REQ:
            ESP_LOGD(TAG, "BLE_GAP_EVENT_PER_SUBEV_DATA_REQ");
            {
                esp_ble_conn_pawr_subev_data_req_t req;
                req.adv_handle = event->periodic_adv_subev_data_req.adv_handle;
                req.subevent_start = event->periodic_adv_subev_data_req.subevent_start;
                req.subevent_data_count = event->periodic_adv_subev_data_req.subevent_data_count;
                if (esp_event_post(BLE_CONN_MGR_EVENTS, ESP_BLE_CONN_EVENT_PER_SUBEV_DATA_REQ, &req,
                                   sizeof(req), portMAX_DELAY) != ESP_OK) {
                    ESP_LOGE(TAG, "Failed to post PER_SUBEV_DATA_REQ");
                }
            }
            break;
        case BLE_GAP_EVENT_PER_SUBEV_RESP:
            ESP_LOGD(TAG, "BLE_GAP_EVENT_PER_SUBEV_RESP");
            {
                uint8_t dl = event->periodic_adv_response.data_length;
                const uint8_t *src = event->periodic_adv_response.data;

                if (dl != 0 && src == NULL) {
                    ESP_LOGW(TAG, "PER_SUBEV_RESP: len=%u data=NULL; drop", (unsigned)dl);
                    dl = 0;
                }
                if (dl > ESP_BLE_CONN_PERIODIC_REPORT_DATA_MAX_LEN) {
                    ESP_LOGW(TAG, "PER_SUBEV_RESP: len=%u exceeds max=%u; truncate",
                             (unsigned)dl, (unsigned)ESP_BLE_CONN_PERIODIC_REPORT_DATA_MAX_LEN);
                    dl = ESP_BLE_CONN_PERIODIC_REPORT_DATA_MAX_LEN;
                }

                esp_ble_conn_pawr_subev_resp_t resp = {0};
                resp.subevent = event->periodic_adv_response.subevent;
                resp.adv_handle = event->periodic_adv_response.adv_handle;
                resp.tx_status = event->periodic_adv_response.tx_status;
                resp.tx_power = event->periodic_adv_response.tx_power;
                resp.rssi = event->periodic_adv_response.rssi;
                resp.cte_type = event->periodic_adv_response.cte_type;
                resp.response_slot = event->periodic_adv_response.response_slot;
                resp.data_status = event->periodic_adv_response.data_status;
                resp.data_length = dl;
                if (dl != 0) {
                    memcpy(resp.data, src, (size_t)dl);
                }
                if (esp_event_post(BLE_CONN_MGR_EVENTS, ESP_BLE_CONN_EVENT_PER_SUBEV_RESP, &resp,
                                   sizeof(resp), portMAX_DELAY) != ESP_OK) {
                    ESP_LOGE(TAG, "Failed to post PER_SUBEV_RESP");
                }
            }
            break;
#endif
        case BLE_GAP_EVENT_NOTIFY_TX:
            esp_ble_conn_link_t *notify_link = esp_ble_conn_link_find_by_handle(event->notify_tx.conn_handle);
            if (notify_link && notify_link->semaphore) {
                if (event->notify_tx.indication) {
                    if (event->notify_tx.status == BLE_HS_EDONE) {
                        notify_link->last_notify_rc = ESP_OK;
                        xSemaphoreGive(notify_link->semaphore);
                    } else if (event->notify_tx.status == BLE_HS_ETIMEOUT) {
                        notify_link->last_notify_rc = ESP_ERR_TIMEOUT;
                        xSemaphoreGive(notify_link->semaphore);
                    }
                } else {
                    if (event->notify_tx.status == 0) {
                        notify_link->last_notify_rc = ESP_OK;
                        xSemaphoreGive(notify_link->semaphore);
                    }
                }
            }
#if defined(CONFIG_BLE_CONN_MGR_GATT_CHANGED_AUTO) && defined(CONFIG_BT_NIMBLE_GATT_CACHING) && \
    (defined(CONFIG_BLE_CONN_MGR_ROLE_PERIPHERAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH))
#if MYNEWT_VAL(BLE_GATT_CACHING)
            if (s_gatt_schema_nvs_pending_ver != 0 && event->notify_tx.indication &&
                event->notify_tx.status == BLE_HS_EDONE &&
                event->notify_tx.attr_handle == ble_svc_gatt_changed_handle()) {
                esp_ble_conn_gatt_schema_commit_nvs(s_gatt_schema_nvs_pending_ver);
                s_gatt_schema_nvs_pending_ver = 0;
            }
#endif
#endif
            if (notify_link) {
                esp_ble_conn_link_unref(notify_link);
            }
            break;
        case BLE_GAP_EVENT_CONNECT:
            /* A new connection was established or a connection attempt failed. */
            if (event->connect.status == 0) {
                rc = ble_gap_conn_find(event->connect.conn_handle, &desc);
                if (rc != ESP_OK) {
                    ESP_LOGE(TAG, "No open connection with the specified handle");
                } else {
                    ESP_LOGI(TAG, "BLE_GAP_EVENT_CONNECT success; conn_handle=%u peer_addr_type=%u peer_addr=" MACSTR,
                             (unsigned)event->connect.conn_handle, (unsigned)desc.peer_ota_addr.type,
                             MAC2STR(desc.peer_ota_addr.val));
                    esp_ble_conn_connect_cb(event, arg, 0);
                }
            } else {
                ESP_LOGD(TAG, "connect failed; status=%d", event->connect.status);
#if defined(CONFIG_BLE_CONN_MGR_ROLE_CENTRAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
                /* Remove pending for failed connection (NimBLE connect event has no peer_addr) */
                ble_addr_t failed_addr = {0};
                bool pending_removed = esp_ble_conn_on_outgoing_connect_failed(0, &failed_addr);
                if (pending_removed) {
                    esp_ble_conn_post_connect_failed(&failed_addr, event->connect.status, 0);
                    ESP_LOGW(TAG, "BLE_GAP_EVENT_CONNECT failed; status=%d hci_status=0x%02x conn_handle=%u pending_addr_type=%u pending_addr=" MACSTR,
                             event->connect.status,
                             (event->connect.status >= 0x200 && event->connect.status <= 0x2ff) ?
                             (unsigned)(event->connect.status - 0x200) : 0xffu,
                             (unsigned)event->connect.conn_handle,
                             (unsigned)failed_addr.type, MAC2STR(failed_addr.val));
                } else {
                    ESP_LOGW(TAG, "BLE_GAP_EVENT_CONNECT failed; status=%d conn_handle=%u no pending peer",
                             event->connect.status, (unsigned)event->connect.conn_handle);
                }
#endif
                /* Outgoing connect retries (e.g. 0x3e) must not tear down PAwR,
                 * and a synced peripheral must stay quiet for AUX_CONNECT_REQ.
                 * pawr_params_set remains true while extended advertising is paused. */
                if (esp_ble_conn_pawr_owns_instance(conn_session) ||
                        esp_ble_conn_periodic_sync_held(conn_session)) {
                    ESP_LOGD(TAG, "Skip adv restart after connect fail; PAwR/sync still active");
                } else {
                    /* Preserve peripheral auto-advertising; central scan policy belongs to the application. */
                    esp_ble_conn_resume_advertising_after_gap(conn_session);
                }
            }
            break;

        case BLE_GAP_EVENT_DISCONNECT:
            ESP_LOGD(TAG, "disconnect; reason=%d ", event->disconnect.reason);
#if defined(CONFIG_BLE_CONN_MGR_ROLE_CENTRAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
            /* A connect attempt that fails after the link was created (e.g. NimBLE connection
             * reattempts exhausted with BLE_ERR_CONN_ESTABLISHMENT) is reported here instead of
             * through BLE_GAP_EVENT_CONNECT, so drop its pending entry to keep retries possible. */
            {
                esp_ble_conn_link_t *link = esp_ble_conn_link_find_by_handle(event->disconnect.conn.conn_handle);
                if (link) {
                    /* An established link cannot own a subsequent pending initiation. */
                    esp_ble_conn_link_unref(link);
                } else if (!esp_ble_conn_pending_remove(&event->disconnect.conn.peer_ota_addr) &&
                           !esp_ble_conn_pending_remove(&event->disconnect.conn.peer_id_addr) &&
                           !ble_gap_conn_active()) {
                    esp_ble_conn_pending_take(0, NULL);
                }
            }
#endif
            conn_session->disconnect_cb(event, arg);

            /* Connection terminated; resume advertising unless PAwR owns this
             * instance (AP, including while paused) or this peripheral still
             * holds a periodic sync (Tag). */
            if (esp_ble_conn_pawr_owns_instance(conn_session) ||
                    esp_ble_conn_periodic_sync_held(conn_session)) {
                ESP_LOGD(TAG, "Skip adv restart after disconnect; PAwR/sync still active");
            } else {
                /* Preserve peripheral auto-advertising; central scan policy belongs to the application. */
                esp_ble_conn_resume_advertising_after_gap(conn_session);
            }
            break;

        case BLE_GAP_EVENT_CONN_UPDATE:
            rc = ble_gap_conn_find(event->conn_update.conn_handle, &desc);
            if (rc == 0) {
                ESP_LOGD(TAG, "conn update, conn_handle=%d itvl_min=%d itvl_max=%d, latency=%d, supervision_timeout=%d",
                    event->conn_update.conn_handle, (unsigned)desc.conn_itvl, (unsigned)desc.conn_itvl, (unsigned)desc.conn_latency, (unsigned)desc.supervision_timeout);

                blecm_evt_conn_param_update_t cpe = {0};
                cpe.conn_handle = event->conn_update.conn_handle;
                cpe.status = event->conn_update.status;
                cpe.params.itvl_min = desc.conn_itvl;
                cpe.params.itvl_max = desc.conn_itvl;
                cpe.params.latency = desc.conn_latency;
                cpe.params.supervision_timeout = desc.supervision_timeout;
                esp_event_post(BLE_CONN_MGR_EVENTS, ESP_BLE_CONN_EVENT_CONN_PARAM_UPDATE, &cpe, sizeof(cpe), portMAX_DELAY);
            }
            break;
        case BLE_GAP_EVENT_PHY_UPDATE_COMPLETE:
            ESP_LOGD(TAG, "phy update, conn_handle=%d tx_phy=%d rx_phy=%d, status=%d", event->phy_updated.conn_handle,
                (unsigned)event->phy_updated.tx_phy, (unsigned)event->phy_updated.rx_phy, (unsigned)event->phy_updated.status);

            esp_ble_conn_event_data_t phy_event = {0};
            phy_event.phy_update.conn_handle = event->phy_updated.conn_handle;
            phy_event.phy_update.status = event->phy_updated.status;
            phy_event.phy_update.tx_phy = event->phy_updated.tx_phy;
            phy_event.phy_update.rx_phy = event->phy_updated.rx_phy;
            esp_event_post(BLE_CONN_MGR_EVENTS, ESP_BLE_CONN_EVENT_PHY_UPDATE_COMPLETE,
                        &phy_event, sizeof(phy_event), portMAX_DELAY);
            break;
        case BLE_GAP_EVENT_ADV_COMPLETE:
#if BLE_CONN_MGR_NIMBLE_USE_EXT_GAP
            if (event->adv_complete.instance != conn_session->ext_adv_handle) {
                break;
            }
            /* reason 0 means the advertising set terminated because a connection
               was established. Restarting connectable advertising with the slot
               taken fails with BLE_HS_ENOMEM and leaves the previously
               configured parameters in force; BLE_GAP_EVENT_DISCONNECT is what
               resumes advertising. */
            if (event->adv_complete.reason == 0) {
                break;
            }
#endif
            /* A synced peripheral must stay quiet (see disconnect path).
             * PAwR AP owns instance 0 even while extended advertising is paused. */
            if (esp_ble_conn_pawr_owns_instance(conn_session) ||
                    esp_ble_conn_periodic_sync_held(conn_session)) {
                ESP_LOGD(TAG, "Skip adv restart after adv complete; PAwR/sync still active");
                break;
            }
            esp_ble_conn_advertise(conn_session);
            break;
        case BLE_GAP_EVENT_SUBSCRIBE:
            /* Handle CCCD (Client Characteristic Configuration Descriptor) update */
            uint16_t conn_handle_sub = event->subscribe.conn_handle;
            uint16_t char_handle = event->subscribe.attr_handle;
            bool notify_enable = event->subscribe.cur_notify != 0;
            bool indicate_enable = event->subscribe.cur_indicate != 0;
            bool attr_found = false;
            bool chr_found = false;
            uint8_t chr_type = 0;
            esp_ble_conn_uuid_t chr_uuid = {0};

            /* Find characteristic by handle */
            if (esp_ble_conn_gatt_lock()) {
                attr_mbuf_t *attr_mbuf = esp_ble_conn_find_attr_with_handle(BLE_CONN_HANDLE_INVALID,
                                                                            char_handle);
                attr_found = attr_mbuf != NULL;
                esp_ble_conn_character_t *subscribe_chr = attr_found ?
                                                          esp_ble_conn_find_character_with_handle(char_handle) : NULL;
                svc_uuid_t *svc_uuid = NULL;

                if (attr_found && !subscribe_chr) {
                    SLIST_FOREACH(svc_uuid, &conn_session->uuid_list, next) {
                        if (svc_uuid->conn_handle != BLE_CONN_HANDLE_INVALID) {
                            continue;
                        }
                        for (int i = 0; i < svc_uuid->svc.nu_lookup_count; i++) {
                            if (BLE_UUID_CMP(attr_mbuf->type, svc_uuid->svc.nu_lookup[i].uuid, attr_mbuf->uuid)) {
                                subscribe_chr = &svc_uuid->svc.nu_lookup[i];
                                break;
                            }
                        }
                        if (subscribe_chr) {
                            break;
                        }
                    }
                }

                if (subscribe_chr) {
                    chr_found = true;
                    chr_type = subscribe_chr->type;
                    chr_uuid = subscribe_chr->uuid;
                }
                esp_ble_conn_gatt_unlock();
            }

            if (attr_found) {
                if (chr_found) {
                    /* Send CCCD update event */
                    esp_ble_conn_cccd_update_t cccd_update = {
                        .conn_handle = conn_handle_sub,
                        .char_handle = char_handle,
                        .uuid_type = chr_type,
                        .uuid = chr_uuid,
                        .notify_enable = notify_enable,
                        .indicate_enable = indicate_enable,
                    };
                    esp_event_post(BLE_CONN_MGR_EVENTS, ESP_BLE_CONN_EVENT_CCCD_UPDATE,
                                   &cccd_update, sizeof(cccd_update), portMAX_DELAY);
                    ESP_LOGD(TAG, "CCCD updated: notify=%d, indicate=%d for char handle=%d UUID type=%d",
                             notify_enable, indicate_enable, char_handle, chr_type);
                } else {
                    ESP_LOGW(TAG, "Characteristic not found for handle=%d", char_handle);
                }
            } else {
                ESP_LOGW(TAG, "Attribute not found for handle=%d", char_handle);
            }
            break;
        case BLE_GAP_EVENT_MTU:
            ESP_LOGD(TAG, "mtu update event; conn_handle=%d cid=%d mtu=%d",
                    event->mtu.conn_handle,
                    event->mtu.channel_id,
                    event->mtu.value);
            conn_session->set_mtu_cb(event, arg);
            break;
        case BLE_GAP_EVENT_REPEAT_PAIRING:
            if (!s_pairing_allowed) {
                return BLE_GAP_REPEAT_PAIRING_IGNORE;
            }
            /* Delete old bond and retry pairing */
            rc = ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc);
            if (rc == 0) {
                ble_store_util_delete_peer(&desc.peer_id_addr);
            }
            return BLE_GAP_REPEAT_PAIRING_RETRY;
        case BLE_GAP_EVENT_ENC_CHANGE:
            rc = ble_gap_conn_find(event->enc_change.conn_handle, &desc);
            if (rc == 0) {
                blecm_evt_enc_change_t ece = {0};
                ece.conn_handle = event->enc_change.conn_handle;
                ece.status = event->enc_change.status;
                ece.encrypted = desc.sec_state.encrypted;
                ece.authenticated = desc.sec_state.authenticated;
                ece.peer_addr_type = desc.peer_ota_addr.type;
                memcpy(ece.peer_addr, desc.peer_ota_addr.val, sizeof(ece.peer_addr));
                esp_event_post(BLE_CONN_MGR_EVENTS, ESP_BLE_CONN_EVENT_ENC_CHANGE, &ece, sizeof(ece), portMAX_DELAY);
            }
            break;
        case BLE_GAP_EVENT_PASSKEY_ACTION:
            if (!s_pairing_allowed) {
                ESP_LOGW(TAG, "Reject passkey action (pairing not allowed), conn=%u",
                         (unsigned)event->passkey.conn_handle);
                if (event->passkey.params.action == BLE_SM_IOACT_NUMCMP) {
                    struct ble_sm_io pkey = {
                        .action = BLE_SM_IOACT_NUMCMP,
                        .numcmp_accept = 0,
                    };
                    (void)ble_sm_inject_io(event->passkey.conn_handle, &pkey);
                }
                (void)ble_gap_terminate(event->passkey.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
                break;
            }
            blecm_evt_passkey_action_t pae = {0};
            pae.conn_handle = event->passkey.conn_handle;
            pae.action = event->passkey.params.action;
            switch (event->passkey.params.action) {
            case BLE_SM_IOACT_DISP:
                pae.action = ESP_BLE_CONN_SM_ACT_DISP;
                pae.passkey = conn_session->local_passkey;
                if (conn_session->local_passkey != 0) {
                    struct ble_sm_io pkey = {
                        .action = BLE_SM_IOACT_DISP,
                        .passkey = conn_session->local_passkey,
                    };
                    int inject_rc = ble_sm_inject_io(event->passkey.conn_handle, &pkey);
                    if (inject_rc != 0) {
                        ESP_LOGE(TAG, "ble_sm_inject_io failed for DISP, conn_handle=%u, rc=%d",
                                (unsigned)event->passkey.conn_handle, inject_rc);
                        pae.action = ESP_BLE_CONN_SM_ACT_NONE;
                    }
                }
                break;
            case BLE_SM_IOACT_NUMCMP:
                pae.action = ESP_BLE_CONN_SM_ACT_NUMCMP;
                pae.passkey = event->passkey.params.numcmp;
                break;
            case BLE_SM_IOACT_INPUT:
                pae.action = ESP_BLE_CONN_SM_ACT_INPUT;
                break;
            case BLE_SM_IOACT_OOB:
                pae.action = ESP_BLE_CONN_SM_ACT_OOB;
                break;
#if MYNEWT_VAL(BLE_SM_SC)
            case BLE_SM_IOACT_OOB_SC:
                pae.action = ESP_BLE_CONN_SM_ACT_OOB_SC;
                break;
#endif
            default:
                pae.action = ESP_BLE_CONN_SM_ACT_NONE;
                break;
            }
            esp_event_post(BLE_CONN_MGR_EVENTS, ESP_BLE_CONN_EVENT_PASSKEY_ACTION, &pae, sizeof(pae), portMAX_DELAY);
            break;
        default:
            break;
    }

    return rc;
}

static int esp_ble_conn_access_cb(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    esp_err_t rc = ESP_OK;
    uint8_t att_status = ESP_IOT_ATT_SUCCESS;
    char buf[BLE_UUID_STR_LEN];

    uint8_t *data_buf = NULL;
    uint16_t data_len = 0;
    uint16_t data_buf_len = 0;

    uint8_t *outbuf = NULL;
    uint16_t outlen = 0;
    esp_ble_conn_character_t *chr = NULL;

    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR || ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        chr = (esp_ble_conn_character_t *)arg;
    }
    if (!chr && ctxt->chr) {
        chr = esp_ble_conn_find_character_with_uuid(ctxt->chr->uuid);
    }

    switch (ctxt->op) {
        case BLE_GATT_ACCESS_OP_READ_CHR:
            ESP_LOGD(TAG, "Read attempted for characteristic UUID = %s, attr_handle = %d",
                            ble_uuid_to_str(ctxt->chr->uuid, buf), attr_handle);
            if (chr && chr->uuid_fn && !chr->uuid_fn(NULL, 0, &outbuf, &outlen, NULL, &att_status)) {
                esp_ble_conn_on_gatts_attr_value_set(BLE_CONN_ATTR_LOCAL_CONN, attr_handle, ctxt->chr->uuid, outlen, outbuf);
            }

            if (esp_ble_conn_on_gatts_attr_value_get(BLE_CONN_ATTR_LOCAL_CONN, attr_handle, &outlen, &outbuf) != 0) {
                ESP_LOGE(TAG, "Failed to read characteristic with attr_handle = %d", attr_handle);
                return ESP_IOT_ATT_INTERNAL_ERROR;
            }

            if (os_mbuf_append(ctxt->om, outbuf, outlen) != 0) {
                ESP_LOGE(TAG, "Failed to append mbuf");
                return ESP_IOT_ATT_INTERNAL_ERROR;
            }

            break;
        case BLE_GATT_ACCESS_OP_WRITE_CHR:
            data_len = OS_MBUF_PKTLEN(ctxt->om);
            ESP_LOGD(TAG, "Write attempt for uuid = %s, attr_handle = %d, data_len = %d",
                            ble_uuid_to_str(ctxt->chr->uuid, buf), attr_handle, data_len);

            /* Empty writes still reach characteristic callbacks. */
            if (data_len == 0) {
                if (chr && chr->uuid_fn) {
                    static const uint8_t empty_byte;
                    (void)chr->uuid_fn(&empty_byte, 0, &outbuf, &outlen, NULL, &att_status);
                    if (outbuf) {
                        free(outbuf);
                    }
                    return att_status;
                }
                ESP_LOGD(TAG, "Empty packet");
                return ESP_IOT_ATT_SUCCESS;
            }

            data_buf = calloc(1, data_len);
            if (data_buf == NULL) {
                ESP_LOGE(TAG, "Error allocating memory for characteristic value");
                return ESP_IOT_ATT_INSUF_RESOURCE;
            }

            rc = ble_hs_mbuf_to_flat(ctxt->om, data_buf, data_len, &data_buf_len);
            if (rc != 0) {
                ESP_LOGE(TAG, "Error getting data from memory buffers");
                free(data_buf);
                return ESP_IOT_ATT_ERR_UNLIKELY;
            }

            if (chr) {
                if (chr->uuid_fn) {
                    rc = chr->uuid_fn(data_buf, data_buf_len, &outbuf, &outlen, NULL, &att_status);
                } else {
                    /* Same delivery as BLE_GAP_EVENT_NOTIFY_RX: esp_event_post (not session queue).
                     * On success, ownership of data_buf passes to the app: handler must free(data_receive.data). */
                    esp_ble_conn_data_t conn_data = {
                        .type = chr->type,
                        .write_conn_id = conn_handle,
                        .uuid = chr->uuid,
                        .data = data_buf,
                        .data_len = data_buf_len,
                    };
                    if (esp_event_post(BLE_CONN_MGR_EVENTS, ESP_BLE_CONN_EVENT_DATA_RECEIVE,
                                       &conn_data, sizeof(conn_data), portMAX_DELAY) == ESP_OK) {
                        data_buf = NULL;
                    } else {
                        ESP_LOGE(TAG, "Failed to post DATA_RECEIVE event");
                    }
                }
            } else {
                ESP_LOGE(TAG, "Error getting character from uuid buffers");
            }

            if (esp_ble_conn_on_gatts_attr_value_set(BLE_CONN_ATTR_LOCAL_CONN, attr_handle, ctxt->chr->uuid, outlen, outbuf) != 0) {
                ESP_LOGE(TAG, "Failed to read characteristic with attr_handle = %d", attr_handle);
                if (data_buf) {
                    free(data_buf);
                }
                return ESP_IOT_ATT_INTERNAL_ERROR;
            }

            if (data_buf) {
                free(data_buf);
            }
            data_buf = NULL;
            break;

        default:
            att_status = ESP_IOT_ATT_ERR_UNLIKELY;
            break;
    }

    return att_status;
}

static void esp_ble_conn_on_reset(int reason)
{
    ESP_LOGE(TAG, "Resetting state; reason=%d", reason);
}

#if defined(CONFIG_BLE_CONN_MGR_GATT_CHANGED_AUTO) && defined(CONFIG_BT_NIMBLE_GATT_CACHING) && \
    (defined(CONFIG_BLE_CONN_MGR_ROLE_PERIPHERAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH))
static void esp_ble_conn_gatt_schema_commit_nvs(uint32_t ver)
{
    nvs_handle_t nvs_handle;
    esp_err_t err;

    err = nvs_open(NVS_NS_BLE_CONN_MGR, NVS_READWRITE, &nvs_handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Persist GATT schema version: nvs_open(RW) failed, err=0x%x", err);
        return;
    }
    err = nvs_set_u32(nvs_handle, NVS_KEY_GATT_SCHEMA_VER, ver);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Persist GATT schema version failed (set), err=0x%x", err);
        nvs_close(nvs_handle);
        return;
    }
    err = nvs_commit(nvs_handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Persist GATT schema version failed (commit), err=0x%x", err);
        nvs_close(nvs_handle);
        return;
    }
    nvs_close(nvs_handle);
}

static void esp_ble_conn_maybe_mark_gatt_changed(void)
{
    nvs_handle_t nvs_handle;
    uint32_t stored_ver = 0;
    uint32_t current_ver = (uint32_t)CONFIG_BLE_CONN_MGR_GATT_SCHEMA_VERSION;
    bool schema_changed = false;
    esp_err_t err;

    /* Read-only first: avoids creating the namespace on every host sync when schema is unchanged. */
    err = nvs_open(NVS_NS_BLE_CONN_MGR, NVS_READONLY, &nvs_handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        schema_changed = true;
        ESP_LOGI(TAG, "No NVS namespace for GATT schema, trigger Service Changed");
    } else if (err != ESP_OK) {
        ESP_LOGW(TAG, "Skip GATT changed check: nvs_open(RO) failed, err=0x%x", err);
        return;
    } else {
        err = nvs_get_u32(nvs_handle, NVS_KEY_GATT_SCHEMA_VER, &stored_ver);
        nvs_close(nvs_handle);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            schema_changed = true;
            ESP_LOGI(TAG, "No stored GATT schema version, trigger Service Changed");
        } else if (err != ESP_OK) {
            ESP_LOGW(TAG, "Skip GATT changed check: nvs_get_u32 failed, err=0x%x", err);
            return;
        } else if (stored_ver != current_ver) {
            schema_changed = true;
            ESP_LOGI(TAG, "GATT schema changed: stored=%" PRIu32 ", current=%" PRIu32, stored_ver, current_ver);
        }
    }

    if (!schema_changed) {
        return;
    }

    ble_svc_gatt_changed(0x0001, 0xFFFF);
    /* Defer NVS until a Service Changed indication is acked so a reset before delivery can re-trigger. */
    s_gatt_schema_nvs_pending_ver = current_ver;
}
#endif

static void esp_ble_conn_on_sync(void)
{
    int rc;

    rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) {
        ESP_LOGE(TAG, "Error loading address");
        return;
    }

    /* Figure out address to use while advertising (no privacy for now) */
    rc = ble_hs_id_infer_auto(0, &s_conn_session->own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "Error determining address type; rc=%d", rc);
        return;
    }

#if defined(CONFIG_BLE_CONN_MGR_GATT_CHANGED_AUTO) && defined(CONFIG_BT_NIMBLE_GATT_CACHING) && \
    (defined(CONFIG_BLE_CONN_MGR_ROLE_PERIPHERAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH))
    esp_ble_conn_maybe_mark_gatt_changed();
#endif

#if defined(CONFIG_BLE_CONN_MGR_ROLE_PERIPHERAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
    /* Begin advertising. */
    esp_ble_conn_advertise(s_conn_session);
#endif

#if defined(CONFIG_BLE_CONN_MGR_ROLE_CENTRAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
    /* Begin scanning for a peripheral to connect to. */
    esp_ble_conn_scan(s_conn_session);
#endif

    /* Notify the application that the NimBLE host is synced and the stack is
       ready (advertising/scanning have begun). */
    esp_event_post(BLE_CONN_MGR_EVENTS, ESP_BLE_CONN_EVENT_STARTED,
                   NULL, 0, portMAX_DELAY);
}

static void esp_ble_conn_on_gatts_register(struct ble_gatt_register_ctxt *ctxt, void *arg)
{
    char buf[BLE_UUID_STR_LEN];
    uint8_t *outbuf = NULL;
    uint8_t att_status = ESP_IOT_ATT_SUCCESS;
    uint16_t outlen = 0;
    esp_ble_conn_character_t *chr = NULL;

    switch (ctxt->op) {
    case BLE_GATT_REGISTER_OP_SVC:
        ESP_LOGD(TAG, "registered service %s with handle=%d",
                 ble_uuid_to_str(ctxt->svc.svc_def->uuid, buf),
                 ctxt->svc.handle);
        break;

    case BLE_GATT_REGISTER_OP_CHR:
        ESP_LOGD(TAG, "registering characteristic %s with "
                 "def_handle=%d val_handle=%d",
                 ble_uuid_to_str(ctxt->chr.chr_def->uuid, buf),
                 ctxt->chr.def_handle,
                 ctxt->chr.val_handle);
        chr = (esp_ble_conn_character_t *)ctxt->chr.chr_def->arg;
        if (!chr) {
            chr = esp_ble_conn_find_character_with_uuid(ctxt->chr.chr_def->uuid);
        }
        if (chr) {
            esp_ble_conn_chr_set_handle(chr, ctxt->chr.val_handle);
            if (chr->uuid_fn) {
                chr->uuid_fn(NULL, 0, &outbuf, &outlen, NULL, &att_status);
            }
        } else {
            ESP_LOGD(TAG, "No characteristic(%s) found", ble_uuid_to_str(ctxt->chr.chr_def->uuid, buf));
        }
        esp_ble_conn_on_gatts_attr_value_set(BLE_CONN_ATTR_LOCAL_CONN, ctxt->chr.val_handle, ctxt->chr.chr_def->uuid, outlen, outbuf);
        break;

    case BLE_GATT_REGISTER_OP_DSC:
        ESP_LOGD(TAG, "registering descriptor %s with handle=%d",
                 ble_uuid_to_str(ctxt->dsc.dsc_def->uuid, buf),
                 ctxt->dsc.handle);
        break;

    default:
        assert(0);
        break;
    }
}

static void esp_ble_conn_host_task(void *param)
{
    /* This function will return only when the BLE host is stopped */
    ESP_LOGD(TAG, "BLE Host Task Started");
    nimble_port_run();

    nimble_port_freertos_deinit();
}

static esp_err_t esp_ble_conn_gatts_init(esp_ble_conn_session_t *conn_session)
{
    esp_err_t rc = ESP_OK;
#if defined(CONFIG_BLE_CONN_MGR_ROLE_PERIPHERAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
    ble_svc_gap_init();
    ble_svc_gatt_init();

    rc = ble_gatts_count_cfg(conn_session->gatt_db);
    if (rc != ESP_OK) {
        return rc;
    }

    rc = ble_gatts_add_svcs(conn_session->gatt_db);
    if (rc != ESP_OK) {
        return rc;
    }
#endif

    return rc;
}

/* Function to add descriptor to characteristic. The value of descriptor is
 * filled with corresponding protocomm endpoint names. Characteristic address,
 * its serial no. and XXX 16 bit standard UUID for descriptor to be provided as
 * input parameters. Returns 0 on success and returns ESP_ERR_NO_MEM on
 * failure. */
static int __attribute__((unused))
ble_gatt_add_char_dsc(struct ble_gatt_chr_def *characteristics, esp_ble_conn_character_t *nu_lookup, int index, uint16_t dsc_uuid)
{
    ble_uuid_t *uuid16 = BLE_UUID16_DECLARE(dsc_uuid);

    /* Allocate memory for 2 descriptors, the 2nd descriptor shall be all NULLs
     * to indicate End of Descriptors. */
    (characteristics + index)->descriptors = (struct ble_gatt_dsc_def *) calloc(2, sizeof(struct ble_gatt_dsc_def));
    if ((characteristics + index)->descriptors == NULL) {
        ESP_LOGE(TAG, "Error while allocating memory for characteristic descriptor");
        return ESP_ERR_NO_MEM;
    }

    (characteristics + index)->descriptors[0].uuid = (ble_uuid_t *) calloc(1, sizeof(ble_uuid16_t));
    if ((characteristics + index)->descriptors[0].uuid == NULL) {
        ESP_LOGE(TAG, "Error while allocating memory for characteristic descriptor");
        return ESP_ERR_NO_MEM;
    }

    memcpy((void *)(characteristics + index)->descriptors[0].uuid, uuid16, sizeof(ble_uuid16_t));
    (characteristics + index)->descriptors[0].att_flags = BLE_ATT_F_READ;
    (characteristics + index)->descriptors[0].access_cb = esp_ble_conn_access_cb;
    (characteristics + index)->descriptors[0].arg = (void *)nu_lookup[index].name;

    return ESP_OK;
}

/* Function to add characteristics to the service. For simplicity the
 * flags and access callbacks are same for all the characteristics. The Fn
 * requires pointer to characteristic of service and index of characteristic,
 * depending upon the index no. individual characteristics can be handled in
 * future. The fn also assumes that the required memory for all characteristics
 * is already allocated while adding corresponding service. Returns 0 on
 * success and returns ESP_ERR_NO_MEM on failure to add characteristic. */
static int
ble_gatt_add_characteristics(struct ble_gatt_chr_def *characteristics, svc_uuid_t *svc_uuid, int index)
{
    /* Allocate space for the characteristics UUID as well */
    ble_uuid_t *ble_uuid = NULL;
    uint8_t     ble_uuid_len = 0;
    ble_uuid_any_t uuid_any;
    esp_ble_conn_character_t *nu_lookup = svc_uuid->svc.nu_lookup;
    switch (nu_lookup[index].type) {
        case BLE_CONN_UUID_TYPE_16:
            ble_uuid_init_from_buf(&uuid_any, &nu_lookup[index].uuid.uuid16, 2);
            ble_uuid = (ble_uuid_t *)&uuid_any.u16;
            ble_uuid_len = sizeof(ble_uuid16_t);
            break;
        case BLE_CONN_UUID_TYPE_32:
            ble_uuid_init_from_buf(&uuid_any, &nu_lookup[index].uuid.uuid32, 4);
            ble_uuid = (ble_uuid_t *)&uuid_any.u32;
            ble_uuid_len = sizeof(ble_uuid32_t);
            break;
        case BLE_CONN_UUID_TYPE_128:
            ble_uuid_init_from_buf(&uuid_any, nu_lookup[index].uuid.uuid128, BLE_UUID128_VAL_LEN);
            ble_uuid = (ble_uuid_t *)&uuid_any.u128;
            ble_uuid_len = sizeof(ble_uuid128_t);
            break;
        default:
            break;
    }
    (characteristics + index)->uuid = (ble_uuid_t *)calloc(1, ble_uuid_len);
    if ((characteristics + index)->uuid == NULL) {
        ESP_LOGE(TAG, "Error allocating memory for characteristic UUID");
        return ESP_ERR_NO_MEM;
    }

    memcpy((void *)(characteristics + index)->uuid, ble_uuid, ble_uuid_len);
    (characteristics + index)->access_cb = esp_ble_conn_access_cb;
    (characteristics + index)->flags = nu_lookup[index].flag;
    (characteristics + index)->arg = &nu_lookup[index];
    (characteristics + index)->val_handle = &svc_uuid->chr_handles[index];

    return ESP_OK;
}

/* Function to add primary service. It also allocates memory for the
 * characteristics. Returns 0 on success, returns ESP_ERR_NO_MEM on failure to
 * add service. */
static int
ble_gatt_add_primary_svcs(struct ble_gatt_svc_def *gatt_db_svcs, int char_count)
{
    gatt_db_svcs->type = BLE_GATT_SVC_TYPE_PRIMARY;

    /* Allocate (number of characteristics + 1) memory for characteristics, the
     * additional characteristic consist of all 0s indicating end of
     * characteristics */
    gatt_db_svcs->characteristics = (struct ble_gatt_chr_def *) calloc((char_count + 1), sizeof(struct ble_gatt_chr_def));
    if (gatt_db_svcs->characteristics == NULL) {
        ESP_LOGE(TAG, "Memory allocation for GATT characteristics failed");
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}

static int
esp_ble_conn_populate_gatt_db(esp_ble_conn_session_t *conn_session)
{
    struct ble_gatt_svc_def *gatt_svr_svcs = NULL;
    svc_uuid_t *svc_uuid = NULL;

    /* Allocate (number of services + 1) memory for services, the additional entry
     * consists of all 0s indicating end of services */
    {
        size_t svc_count = 0;
        SLIST_FOREACH(svc_uuid, &conn_session->uuid_list, next) {
            if (svc_uuid->conn_handle == BLE_CONN_HANDLE_INVALID) {
                svc_count++;
            }
        }
        gatt_svr_svcs = (struct ble_gatt_svc_def *) calloc(svc_count + 1, sizeof(struct ble_gatt_svc_def));
    }
    if (gatt_svr_svcs == NULL) {
        ESP_LOGE(TAG, "Error allocating memory for GATT services");
        return ESP_ERR_NO_MEM;
    }
    uint8_t         index = 0;
    SLIST_FOREACH(svc_uuid, &conn_session->uuid_list, next) {
        if (svc_uuid->conn_handle != BLE_CONN_HANDLE_INVALID) {
            continue;
        }
        /* Allocate space for 1st service UUID as well*/
        ble_uuid_t *ble_uuid = NULL;
        uint8_t     ble_uuid_len = 0;
        ble_uuid_any_t uuid_any;
        switch (svc_uuid->svc.type) {
            case BLE_CONN_UUID_TYPE_16:
                ble_uuid_init_from_buf(&uuid_any, &svc_uuid->svc.uuid.uuid16, 2);
                ble_uuid = (ble_uuid_t *)&uuid_any.u16;
                ble_uuid_len = sizeof(ble_uuid16_t);
                break;
            case BLE_CONN_UUID_TYPE_32:
                ble_uuid_init_from_buf(&uuid_any, &svc_uuid->svc.uuid.uuid32, 4);
                ble_uuid = (ble_uuid_t *)&uuid_any.u32;
                ble_uuid_len = sizeof(ble_uuid32_t);
                break;
            case BLE_CONN_UUID_TYPE_128:
                ble_uuid_init_from_buf(&uuid_any, svc_uuid->svc.uuid.uuid128, BLE_UUID128_VAL_LEN);
                ble_uuid = (ble_uuid_t *)&uuid_any.u128;
                ble_uuid_len = sizeof(ble_uuid128_t);
                break;
            default:
                break;
        }
        gatt_svr_svcs[index].uuid = (ble_uuid_t *) calloc(1, ble_uuid_len);
        if (gatt_svr_svcs[index].uuid == NULL) {
            ESP_LOGE(TAG, "Error allocating memory for GATT service UUID");
            return ESP_ERR_NO_MEM;
        }

        /* Prepare UUID for primary service from config service UUID. */
        memcpy((void *)gatt_svr_svcs[index].uuid, ble_uuid, ble_uuid_len);

        /* GATT: Add primary service. */
        int rc = ble_gatt_add_primary_svcs(&gatt_svr_svcs[index], svc_uuid->svc.nu_lookup_count);
        if (rc != 0) {
            ESP_LOGE(TAG, "Error adding primary service !!!");
            return rc;
        }

        for (int i = 0 ; i < svc_uuid->svc.nu_lookup_count; i++) {
            /* GATT: Add characteristics to the service at index no. i*/
            rc = ble_gatt_add_characteristics((void *)gatt_svr_svcs[index].characteristics, svc_uuid, i);
            if (rc != 0) {
                ESP_LOGE(TAG, "Error adding GATT characteristic !!!");
                return rc;
            }
        }

        index ++;
    }

    conn_session->gatt_db = gatt_svr_svcs;

    return ESP_OK;
}

static void ble_gatt_svc_free(struct ble_gatt_svc_def *gatt_db_svcs, uint8_t nu_loopup_count)
{
    /* Free up gatt_db memory if exists */
    if (gatt_db_svcs->characteristics) {
        for (int i = 0; i < nu_loopup_count; i++) {
            if ((gatt_db_svcs->characteristics + i)->descriptors) {
                if ((gatt_db_svcs->characteristics + i)->descriptors->uuid) {
                    free((void *)(gatt_db_svcs->characteristics + i)->descriptors->uuid);
                    (gatt_db_svcs->characteristics + i)->descriptors->uuid = NULL;
                }

                free((gatt_db_svcs->characteristics + i)->descriptors);
            }

            if ((gatt_db_svcs->characteristics + i)->uuid) {
                free((void *)(gatt_db_svcs->characteristics + i)->uuid);
            }
        }

        free((void *)(gatt_db_svcs->characteristics));
        gatt_db_svcs->characteristics = NULL;
    }

    if (gatt_db_svcs->uuid) {
        free((void *)gatt_db_svcs->uuid);
        gatt_db_svcs->uuid = NULL;
    }
}

static void esp_ble_conn_connect_cb(struct ble_gap_event *event, void *arg, uint32_t attempt_id)
{
    esp_ble_conn_session_t *conn_session = arg;
    struct ble_gap_conn_desc desc = {0};
    esp_ble_conn_link_t *link = NULL;
    bool desc_found = false;
    bool outgoing = false;

    if (ble_gap_conn_find(event->connect.conn_handle, &desc) == 0) {
        desc_found = true;
        outgoing = attempt_id != 0 || esp_ble_conn_pending_remove(&desc.peer_ota_addr);
        if (!outgoing) {
            ESP_LOGD(TAG, "Connected peer not in pending list, may be incoming connect");
        }
        link = esp_ble_conn_link_add(event->connect.conn_handle, &desc.peer_ota_addr);
        if (!link) {
            ESP_LOGW(TAG, "Failed to create link context for conn_handle=%d", event->connect.conn_handle);
            ble_gap_terminate(event->connect.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            return;
        }
    } else {
        ESP_LOGW(TAG, "Unable to find connection descriptor for conn_handle=%d", event->connect.conn_handle);
        ble_gap_terminate(event->connect.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        return;
    }

#if defined(CONFIG_BLE_CONN_MGR_ROLE_CENTRAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
    /* Exchange MTU before GATT writes. Default ATT MTU 23 cannot carry ESL
     * key material (24 bytes) or OTS image objects. */
    {
        uint16_t pref = MYNEWT_VAL(BLE_ATT_PREFERRED_MTU);
        if (pref < 27) {
            pref = 247;
        }
        int mtu_rc = ble_att_set_preferred_mtu(pref);
        if (mtu_rc == 0) {
            mtu_rc = ble_gattc_exchange_mtu(event->connect.conn_handle, NULL, NULL);
        }
        if (mtu_rc != 0 && mtu_rc != BLE_HS_EALREADY) {
            ESP_LOGW(TAG, "MTU exchange start failed conn=%d rc=%d",
                     event->connect.conn_handle, mtu_rc);
        }
    }

    /* Discover GATT only on outgoing (central) links. Incoming phone/NUS
     * connections share uuid_list; mixing handle ranges from two peers makes
     * ESL writes hit the wrong characteristic and hang until timeout. */
    if (outgoing) {
        esp_ble_conn_disc_ctx_t *disc_ctx = calloc(1, sizeof(esp_ble_conn_disc_ctx_t));
        if (disc_ctx) {
            disc_ctx->conn_session = conn_session;
            disc_ctx->conn_handle = event->connect.conn_handle;
            esp_ble_conn_disc_svcs(disc_ctx);
        } else {
            ESP_LOGE(TAG, "Failed to allocate discovery context for conn_handle=%d", event->connect.conn_handle);
        }
    } else {
        ESP_LOGI(TAG, "Skip GATT client discovery on incoming conn=%d", event->connect.conn_handle);
    }
#endif

    esp_ble_conn_event_send(conn_session, ESP_BLE_CONN_EVENT_CONNECTED, NULL, 0, NULL);
    if (link && link->queue) {
        esp_ble_conn_event_ctx_t event_ctx = {
            .event = ESP_BLE_CONN_EVENT_CONNECTED,
            .data_len = 0,
            .data = NULL,
            .handle = NULL,
        };
        xQueueSend(link->queue, &event_ctx, 0);
    }
    if (link) {
        esp_ble_conn_link_unref(link);
    }
    if (desc_found) {
        blecm_evt_connected_t cev = {0};
        cev.conn_handle = event->connect.conn_handle;
        cev.peer_addr_type = desc.peer_ota_addr.type;
        cev.attempt_id = attempt_id;
        memcpy(cev.peer_addr, desc.peer_ota_addr.val, sizeof(cev.peer_addr));
        esp_event_post(BLE_CONN_MGR_EVENTS, ESP_BLE_CONN_EVENT_CONNECTED, &cev, sizeof(cev), portMAX_DELAY);
    }
}

static void esp_ble_conn_disconnect_cb(struct ble_gap_event *event, void *arg)
{
    esp_ble_conn_session_t *conn_session = arg;
    uint16_t disc_handle = event->disconnect.conn.conn_handle;
    esp_ble_conn_link_t *link = esp_ble_conn_link_find_by_handle(disc_handle);

    s_last_disconnect_reason = event->disconnect.reason;
    s_last_disconnect_conn_handle = disc_handle;
    if (link && link->queue) {
        esp_ble_conn_event_ctx_t event_ctx = {
            .event = ESP_BLE_CONN_EVENT_DISCONNECTED,
            .data_len = 0,
            .data = NULL,
            .handle = NULL,
        };
        xQueueSend(link->queue, &event_ctx, 0);
    }
    if (link) {
        esp_ble_conn_link_unref(link);
    }
    esp_ble_conn_link_remove(disc_handle, event->disconnect.reason);

    esp_ble_conn_event_send(conn_session, ESP_BLE_CONN_EVENT_DISCONNECTED, NULL, 0, NULL);
    {
        blecm_evt_disconnected_t dev = {0};
        dev.conn_handle = disc_handle;
        dev.reason = event->disconnect.reason;
        dev.peer_addr_type = event->disconnect.conn.peer_ota_addr.type;
        memcpy(dev.peer_addr, event->disconnect.conn.peer_ota_addr.val, sizeof(dev.peer_addr));
        esp_event_post(BLE_CONN_MGR_EVENTS, ESP_BLE_CONN_EVENT_DISCONNECTED, &dev, sizeof(dev), portMAX_DELAY);
    }
}

static void esp_ble_conn_set_mtu_cb(struct ble_gap_event *event, void *arg)
{
    blecm_evt_mtu_update_t mtu_ev = {0};
    mtu_ev.conn_handle = event->mtu.conn_handle;
    mtu_ev.channel_id = event->mtu.channel_id;
    mtu_ev.mtu = event->mtu.value;
    esp_event_post(BLE_CONN_MGR_EVENTS, ESP_BLE_CONN_EVENT_MTU, &mtu_ev, sizeof(mtu_ev), portMAX_DELAY);
    (void)arg;
}

static void esp_ble_conn_del_svc(esp_ble_conn_svc_t *svc)
{
    if (svc->nu_lookup) {
        for (uint8_t i = 0; i < svc->nu_lookup_count; i++) {
            if (svc->nu_lookup[i].name) {
                free((void *)svc->nu_lookup[i].name);
                svc->nu_lookup[i].name = NULL;
            }
        }

        free(svc->nu_lookup);
        svc->nu_lookup = NULL;
    }
}

#if !defined(CONFIG_BLE_CONN_MGR_EXTENDED_ADV)
static esp_err_t esp_ble_conn_rebuild_auto_adv_data(esp_ble_conn_session_t *conn_session,
                                                    const char *name_candidate);
static esp_err_t esp_ble_conn_rebuild_auto_scan_rsp_data(esp_ble_conn_session_t *conn_session,
                                                         const char *name_candidate);
#endif

esp_err_t esp_ble_conn_init(esp_ble_conn_config_t *config)
{
    if (!config || s_conn_session || config->auto_connect_timeout_ms < 0) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_ble_conn_session_t *conn_session = (esp_ble_conn_session_t *)calloc(1, sizeof(esp_ble_conn_session_t));
    if (!conn_session) {
        return ESP_ERR_NO_MEM;
    }
    s_mgr_ctx_ptr = &conn_session->mgr_ctx;
    conn_session->auto_connect_timeout_ms = config->auto_connect_timeout_ms ?
                                            config->auto_connect_timeout_ms : BLE_CONN_MGR_AUTO_CONNECT_TIMEOUT_MS;

    s_mgr_ctx.scan_cb = NULL;
    s_mgr_ctx.scan_cb_arg = NULL;
    s_mgr_ctx.list_lock = xSemaphoreCreateMutex();
    if (!s_mgr_ctx.list_lock) {
        s_mgr_ctx_ptr = &s_mgr_ctx_fallback;
        free(conn_session);
        goto ble_init_error;
    }
    s_conn_session = conn_session;
#if defined(CONFIG_BLE_CONN_MGR_ROLE_CENTRAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
    s_mgr_ctx.connect_lock = xSemaphoreCreateMutex();
    if (!s_mgr_ctx.connect_lock) {
        goto ble_init_error;
    }
#endif
    conn_session->gatt_lock = xSemaphoreCreateRecursiveMutex();
    if (!conn_session->gatt_lock) {
        ESP_LOGE(TAG, "Allocate GATT cache mutex failed");
        goto ble_init_error;
    }
    s_last_disconnect_reason = BLE_CONN_DISCONNECT_REASON_INVALID;
    s_last_disconnect_conn_handle = BLE_CONN_HANDLE_INVALID;
    SLIST_INIT(&s_mgr_ctx.link_list);
    SLIST_INIT(&s_mgr_ctx.pending_list);

    conn_session->queue = xQueueCreate(1, sizeof(esp_ble_conn_event_ctx_t));
    if (!conn_session->queue) {
        ESP_LOGE(TAG, "Allocate memory for BLE queue error!");
        goto ble_init_error;
    }

    /* Store BLE device name (peripheral) and remote name (central) internally */
    const char *local_src = config->device_name[0] != '\0' ? (const char *)config->device_name : NULL;
    const char *remote_src = config->remote_name[0] != '\0' ? (const char *)config->remote_name : NULL;
    if (local_src) {
        conn_session->device_name = (uint8_t *)strndup(local_src, strlen(local_src));
        if (!conn_session->device_name) {
            ESP_LOGE(TAG, "Allocate memory for BLE local name error!");
            goto ble_init_error;
        }
    } else {
        conn_session->device_name = NULL;
    }
    if (remote_src) {
        conn_session->remote_name = (uint8_t *)strndup(remote_src, strlen(remote_src));
        if (!conn_session->remote_name) {
            ESP_LOGE(TAG, "Allocate memory for BLE remote name error!");
            goto ble_init_error;
        }
    } else {
        conn_session->remote_name = NULL;
    }

    /* Set default advertising parameters (can be overridden via esp_ble_conn_adv_params_set) */
    esp_ble_conn_set_default_adv_params(conn_session);
    conn_session->ext_adv_handle = conn_session->adv_params_cfg.adv_handle;
    conn_session->adv_params_set = false;

#if defined(CONFIG_BLE_CONN_MGR_EXTENDED_ADV)
    if (config->extended_adv_data) {
        conn_session->adv_data_len = MIN(config->extended_adv_len, CONFIG_BT_NIMBLE_EXT_ADV_MAX_SIZE);
        conn_session->adv_data_buf = calloc(1, conn_session->adv_data_len);
        if (conn_session->adv_data_buf == NULL) {
            ESP_LOGE(TAG, "Allocate memory for extended advertisement data error!");
            goto ble_init_error;
        }
        memcpy(conn_session->adv_data_buf,  config->extended_adv_data, conn_session->adv_data_len);
    }

    if (config->extended_adv_rsp_data) {
        conn_session->adv_rsp_data_len = MIN(config->extended_adv_rsp_len, CONFIG_BT_NIMBLE_EXT_ADV_MAX_SIZE);
        conn_session->adv_rsp_data_buf = calloc(1, conn_session->adv_rsp_data_len);
        if (conn_session->adv_rsp_data_buf == NULL) {
            ESP_LOGE(TAG, "Allocate memory for extended advertisement response data error!");
            goto ble_init_error;
        }
        memcpy(conn_session->adv_rsp_data_buf,  config->extended_adv_rsp_data, conn_session->adv_rsp_data_len);
    }

#if defined(CONFIG_BLE_CONN_MGR_PERIODIC_ADV)
    if (config->periodic_adv_data) {
        conn_session->per_adv_data_len = MIN(config->periodic_adv_len, CONFIG_BT_NIMBLE_EXT_ADV_MAX_SIZE);
        conn_session->per_adv_data_buf = calloc(1, conn_session->per_adv_data_len);
        if (conn_session->per_adv_data_buf == NULL) {
            ESP_LOGE(TAG, "Allocate memory for periodic advertisement data error!");
            goto ble_init_error;
        }
        memcpy(conn_session->per_adv_data_buf,  config->periodic_adv_data, conn_session->per_adv_data_len);
    }
#endif

    /* Custom extended_adv_data already contains the full AD. Otherwise keep
     * include_service_uuid so ext_advertise can put the UUID in AD fields
     * (legacy auto-build below is compiled out when EXTENDED_ADV is on). */
    if (!config->extended_adv_data && config->include_service_uuid) {
        conn_session->adv_data_auto_include_uuid = true;
        if (config->adv_uuid_type == 0 || config->adv_uuid_type == BLE_CONN_UUID_TYPE_16) {
            conn_session->adv_data_auto_uuid_type = BLE_CONN_UUID_TYPE_16;
            conn_session->adv_data_auto_uuid16 = config->adv_uuid16;
        } else if (config->adv_uuid_type == BLE_CONN_UUID_TYPE_128) {
            conn_session->adv_data_auto_uuid_type = BLE_CONN_UUID_TYPE_128;
            memcpy(conn_session->adv_data_auto_uuid128, config->adv_uuid128,
                   sizeof(conn_session->adv_data_auto_uuid128));
        } else {
            ESP_LOGE(TAG, "Unsupported UUID type: %d", config->adv_uuid_type);
            goto ble_init_error;
        }
    }

#else
    memcpy(conn_session->broadcast_data, config->broadcast_data, BROADCAST_PARAM_LEN);
    conn_session->adv_rsp_auto_built = true;

    if ((conn_session->device_name && conn_session->device_name[0] != '\0') ||
            config->include_service_uuid) {
        esp_err_t adv_err;

        conn_session->adv_data_auto_built = true;
        conn_session->adv_data_auto_include_uuid = config->include_service_uuid ? true : false;
        if (config->include_service_uuid) {
            if (config->adv_uuid_type == 0 || config->adv_uuid_type == BLE_CONN_UUID_TYPE_16) {
                conn_session->adv_data_auto_uuid_type = BLE_CONN_UUID_TYPE_16;
                conn_session->adv_data_auto_uuid16 = config->adv_uuid16;
            } else if (config->adv_uuid_type == BLE_CONN_UUID_TYPE_128) {
                conn_session->adv_data_auto_uuid_type = BLE_CONN_UUID_TYPE_128;
                memcpy(conn_session->adv_data_auto_uuid128, config->adv_uuid128,
                       sizeof(conn_session->adv_data_auto_uuid128));
            } else {
                ESP_LOGE(TAG, "Unsupported UUID type: %d", config->adv_uuid_type);
                goto ble_init_error;
            }
        }

        adv_err = esp_ble_conn_rebuild_auto_adv_data(conn_session, NULL);
        if (adv_err != ESP_OK) {
            ESP_LOGE(TAG, "Build legacy advertisement data error: %s", esp_err_to_name(adv_err));
            goto ble_init_error;
        }
    }

    {
        esp_err_t rsp_err = esp_ble_conn_rebuild_auto_scan_rsp_data(conn_session, NULL);
        if (rsp_err != ESP_OK) {
            ESP_LOGE(TAG, "Build legacy scan response data error: %s", esp_err_to_name(rsp_err));
            goto ble_init_error;
        }
    }
#endif

    SLIST_INIT(&conn_session->uuid_list);
    SLIST_INIT(&conn_session->mbuf_list);
#if MYNEWT_VAL(BLE_L2CAP_COC_MAX_NUM) >= 1
    SLIST_INIT(&conn_session->l2cap_coc_cb_list);
#endif

    conn_session->disconnect_cb = esp_ble_conn_disconnect_cb;
    conn_session->set_mtu_cb = esp_ble_conn_set_mtu_cb;

    ESP_LOGD(TAG, "BLE Connection Management: v%d.%d.%d\n", BLE_CONN_MGR_VER_MAJOR, BLE_CONN_MGR_VER_MINOR, BLE_CONN_MGR_VER_PATCH);

    return ESP_OK;

ble_init_error:
    esp_ble_conn_deinit();
    return ESP_FAIL;
}

esp_err_t esp_ble_conn_deinit(void)
{
    svc_uuid_t *svc_uuid = NULL;
    attr_mbuf_t *attr_mbuf = NULL;
    esp_ble_conn_session_t *conn_session = s_conn_session;

    if (!conn_session) {
        esp_ble_conn_cleanup_pending_and_links();
        if (s_mgr_ctx.list_lock) {
            vSemaphoreDelete(s_mgr_ctx.list_lock);
            s_mgr_ctx.list_lock = NULL;
        }
        return ESP_ERR_INVALID_ARG;
    }

    if (conn_session->device_name) {
        free(conn_session->device_name);
        conn_session->device_name = NULL;
    }
    if (conn_session->remote_name) {
        free(conn_session->remote_name);
        conn_session->remote_name = NULL;
    }

    if (conn_session->adv_data_buf) {
        free(conn_session->adv_data_buf);
        conn_session->adv_data_buf = NULL;
    }

    if (conn_session->adv_rsp_data_buf) {
        free(conn_session->adv_rsp_data_buf);
        conn_session->adv_rsp_data_buf = NULL;
    }

#if defined(CONFIG_BLE_CONN_MGR_PERIODIC_ADV)
    if (conn_session->per_adv_data_buf) {
        free(conn_session->per_adv_data_buf);
        conn_session->per_adv_data_buf = NULL;
    }
#endif

    if (conn_session->queue) {
        vQueueDelete(conn_session->queue);
        conn_session->queue = NULL;
    }
    if (conn_session->gatt_db) {
        struct ble_gatt_svc_def *gatt_svr_svcs = conn_session->gatt_db;
        size_t idx = 0;
        SLIST_FOREACH(svc_uuid, &conn_session->uuid_list, next) {
            if (svc_uuid->conn_handle != BLE_CONN_HANDLE_INVALID) {
                continue;
            }
            if (gatt_svr_svcs[idx].type == 0) {
                break;
            }
            ble_gatt_svc_free(&gatt_svr_svcs[idx], svc_uuid->svc.nu_lookup_count);
            idx++;
        }
        free(conn_session->gatt_db);
        conn_session->gatt_db = NULL;
    }

    while (!SLIST_EMPTY(&conn_session->uuid_list)) {
        svc_uuid = SLIST_FIRST(&conn_session->uuid_list);
        SLIST_REMOVE_HEAD(&conn_session->uuid_list, next);
        free(svc_uuid->chr_handles);
        svc_uuid->chr_handles = NULL;
        esp_ble_conn_del_svc(&svc_uuid->svc);
#if defined(CONFIG_BLE_CONN_MGR_ROLE_CENTRAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
        esp_ble_conn_svc_uuid_del(svc_uuid);
#endif
        free(svc_uuid);
        svc_uuid = NULL;
    }

    while (!SLIST_EMPTY(&conn_session->mbuf_list)) {
        attr_mbuf = SLIST_FIRST(&conn_session->mbuf_list);
        SLIST_REMOVE_HEAD(&conn_session->mbuf_list, next);
        if (attr_mbuf->outbuf) {
            free(attr_mbuf->outbuf);
            attr_mbuf->outbuf = NULL;
        }
        free(attr_mbuf);
        attr_mbuf = NULL;
    }

#if MYNEWT_VAL(BLE_L2CAP_COC_MAX_NUM) >= 1
    while (!SLIST_EMPTY(&conn_session->l2cap_coc_cb_list)) {
        esp_ble_conn_l2cap_coc_cb_ctx_t *ctx = SLIST_FIRST(&conn_session->l2cap_coc_cb_list);
        SLIST_REMOVE_HEAD(&conn_session->l2cap_coc_cb_list, next);
        free(ctx);
    }
#endif

    s_mgr_ctx.scan_cb = NULL;
    s_mgr_ctx.scan_cb_arg = NULL;
    s_last_disconnect_reason = BLE_CONN_DISCONNECT_REASON_INVALID;
    s_last_disconnect_conn_handle = BLE_CONN_HANDLE_INVALID;
    esp_ble_conn_cleanup_pending_and_links();
    if (conn_session->gatt_lock) {
        vSemaphoreDelete(conn_session->gatt_lock);
        conn_session->gatt_lock = NULL;
    }
#if defined(CONFIG_BLE_CONN_MGR_ROLE_CENTRAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
    if (s_mgr_ctx.connect_lock) {
        vSemaphoreDelete(s_mgr_ctx.connect_lock);
        s_mgr_ctx.connect_lock = NULL;
    }
#endif
    if (s_mgr_ctx.list_lock) {
        vSemaphoreDelete(s_mgr_ctx.list_lock);
        s_mgr_ctx.list_lock = NULL;
    }

    free(conn_session);
    s_conn_session = NULL;
    s_mgr_ctx_ptr = &s_mgr_ctx_fallback;
    memset(&s_mgr_ctx_fallback, 0, sizeof(s_mgr_ctx_fallback));

    return ESP_OK;
}

#ifdef CONFIG_BLE_CONN_MGR_SM_REJECT_STORE_OVERFLOW
static int reject_store_overflow(struct ble_store_status_event *event, void *arg)
{
    (void)arg;
    ESP_LOGW(TAG, "NimBLE store full (event=%d); preserving existing peers", event->event_code);
    return BLE_HS_ESTORE_CAP;
}
#endif

esp_err_t esp_ble_conn_start(void)
{
    esp_err_t rc = ESP_OK;
    esp_ble_conn_session_t *conn_session = s_conn_session;

    if (!conn_session) {
        return ESP_ERR_INVALID_ARG;
    }

    if (esp_ble_conn_populate_gatt_db(conn_session) != ESP_OK) {
        ESP_LOGE(TAG, "Invalid GATT database count");
        return ESP_FAIL;
    }

#if ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(5, 0, 0)
    ESP_ERROR_CHECK(esp_nimble_hci_and_controller_init());
#endif
    nimble_port_init();
    conn_session->nimble_initialized = true;

    /* Initialize the NimBLE host configuration. */
    ble_hs_cfg.reset_cb = esp_ble_conn_on_reset;
    ble_hs_cfg.sync_cb =  esp_ble_conn_on_sync;
    ble_hs_cfg.gatts_register_cb = esp_ble_conn_on_gatts_register;
#ifdef CONFIG_BLE_CONN_MGR_SM_REJECT_STORE_OVERFLOW
    ble_hs_cfg.store_status_cb = reject_store_overflow;
#else
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
#endif

    /* Initialize security manager configuration in NimBLE host  */
#ifdef CONFIG_BLE_CONN_MGR_SM
    ble_hs_cfg.sm_io_cap = CONFIG_BLE_CONN_MGR_SM_IO_TYPE;
    ble_hs_cfg.sm_oob_data_flag = !!(CONFIG_BLE_CONN_MGR_SM_CAP & BIT(0));
    ble_hs_cfg.sm_bonding = !!(CONFIG_BLE_CONN_MGR_SM_CAP & BIT(1));
    ble_hs_cfg.sm_mitm = !!(CONFIG_BLE_CONN_MGR_SM_CAP & BIT(2));
    ble_hs_cfg.sm_sc = !!(CONFIG_BLE_CONN_MGR_SM_CAP & BIT(3));
    ble_hs_cfg.sm_our_key_dist = CONFIG_BLE_CONN_MGR_SM_KEY_DIST;
    ble_hs_cfg.sm_their_key_dist = CONFIG_BLE_CONN_MGR_SM_KEY_DIST;
#else
    /* Keep SM behavior configurable even when BLE_CONN_MGR_SM is disabled. */
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_NO_IO; /* Just Works */
    ble_hs_cfg.sm_oob_data_flag = !!(CONFIG_BLE_CONN_MGR_SM_DEFAULT_CAP & BIT(0));
    ble_hs_cfg.sm_bonding = !!(CONFIG_BLE_CONN_MGR_SM_DEFAULT_CAP & BIT(1));
    ble_hs_cfg.sm_mitm = !!(CONFIG_BLE_CONN_MGR_SM_DEFAULT_CAP & BIT(2));
    ble_hs_cfg.sm_sc = !!(CONFIG_BLE_CONN_MGR_SM_DEFAULT_CAP & BIT(3));
    ble_hs_cfg.sm_our_key_dist = CONFIG_BLE_CONN_MGR_SM_DEFAULT_KEY_DIST;
    ble_hs_cfg.sm_their_key_dist = CONFIG_BLE_CONN_MGR_SM_DEFAULT_KEY_DIST;
#endif

    rc = esp_ble_conn_gatts_init(conn_session);
    if (rc != 0) {
        ESP_LOGE(TAG, "Error init gatt service");
        return rc;
    }

    /* Set device name, configure response data to be sent while advertising */
    rc = ble_svc_gap_device_name_set(conn_session->device_name ? (const char *)conn_session->device_name : "ESP");
    if (rc != 0) {
        ESP_LOGE(TAG, "Error setting device name");
        return rc;
    }

    ble_svc_gap_set_chr_changed_cb(esp_ble_conn_gap_chr_changed);

    /* XXX Need to have template for store */
    ble_store_config_init();
    nimble_port_freertos_init(esp_ble_conn_host_task);

    return ESP_OK;
}

esp_err_t esp_ble_conn_stop(void)
{
    esp_err_t ret = ESP_OK;
    esp_ble_conn_session_t *conn_session = s_conn_session;

    if (conn_session != NULL ) {
        ble_svc_gap_set_chr_changed_cb(NULL);
#if BLE_CONN_MGR_NIMBLE_USE_EXT_GAP && defined(CONFIG_BLE_CONN_MGR_EXTENDED_ADV) && defined(CONFIG_BLE_CONN_MGR_PERIODIC_ADV) && \
    (defined(CONFIG_BLE_CONN_MGR_ROLE_PERIPHERAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH))
        ret = ble_gap_periodic_adv_stop(conn_session->ext_adv_handle);
        if (ret) {
            ESP_LOGD(TAG, "Error in stopping periodic advertisement with err code = %d", ret);
        }
#endif
#if defined(CONFIG_BLE_CONN_MGR_ROLE_PERIPHERAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
#if BLE_CONN_MGR_NIMBLE_USE_EXT_GAP
        ret = ble_gap_ext_adv_stop(conn_session->ext_adv_handle);
        if (ret) {
            ESP_LOGD(TAG, "Error in stopping ext advertisement with err code = %d", ret);
        }
        ret = ble_gap_ext_adv_remove(conn_session->ext_adv_handle);
        if (ret) {
            ESP_LOGD(TAG, "Error in remove ext advertisement with err code = %d", ret);
        }
#else
        ret = ble_gap_adv_stop();
        if (ret) {
            ESP_LOGD(TAG, "Error in stopping advertisement with err code = %d", ret);
        }
#endif
#endif
#if defined(CONFIG_BLE_CONN_MGR_PERIODIC_SYNC) || defined(CONFIG_BLE_CONN_MGR_PERIODIC_SYNC_TRANSFER)
        ret = ble_gap_periodic_adv_sync_terminate(conn_session->periodic_sync_handle);
        if (ret) {
            ESP_LOGD(TAG, "Error in terminate synchronization procedure with err code = %d", ret);
        }
#endif

        ret = nimble_port_stop();
        if (ret == ESP_OK) {
            nimble_port_deinit();
            conn_session->nimble_initialized = false;
#if ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(5, 0, 0)
            esp_nimble_hci_and_controller_deinit();
#endif
        }

        return ret;
    }

    return ESP_ERR_INVALID_ARG;
}

esp_err_t esp_ble_conn_set_mtu(uint16_t mtu)
{
    if (!s_conn_session) {
        return ESP_ERR_INVALID_ARG;
    }
    (void)mtu; /* MTU is negotiated per connection; stored in esp_ble_conn_link_t */
    ESP_LOGW(TAG, "esp_ble_conn_set_mtu is legacy no-op; use esp_ble_conn_mtu_update(conn_handle, mtu)");
    return ESP_OK;
}

esp_err_t esp_ble_conn_adv_params_set(const esp_ble_conn_adv_params_t *params)
{
    if (!s_conn_session) {
        return ESP_ERR_INVALID_STATE;
    }
    if (params) {
#if BLE_CONN_MGR_NIMBLE_USE_EXT_GAP
        if (params->adv_handle >= BLE_ADV_INSTANCES) {
            ESP_LOGE(TAG, "adv_handle %u is out of range (NimBLE BLE_ADV_INSTANCES=%u)",
                     (unsigned)params->adv_handle, (unsigned)BLE_ADV_INSTANCES);
            return ESP_ERR_INVALID_ARG;
        }
#endif
        s_conn_session->adv_params_cfg = *params;
        s_conn_session->adv_params_set = true;
    } else {
        esp_ble_conn_set_default_adv_params(s_conn_session);
        s_conn_session->adv_params_set = false;
    }
#if !defined(CONFIG_BLE_CONN_MGR_EXTENDED_ADV)
    if (s_conn_session->adv_data_auto_built) {
        esp_err_t err = esp_ble_conn_rebuild_auto_adv_data(s_conn_session, NULL);
        if (err != ESP_OK) {
            return err;
        }
        err = esp_ble_conn_rebuild_auto_scan_rsp_data(s_conn_session, NULL);
        if (err != ESP_OK) {
            return err;
        }
    }
#endif
    return ESP_OK;
}

esp_err_t esp_ble_conn_adv_params_get(esp_ble_conn_adv_params_t *out_params)
{
    if (!s_conn_session) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!out_params) {
        return ESP_ERR_INVALID_ARG;
    }

    *out_params = s_conn_session->adv_params_cfg;
    return ESP_OK;
}

static uint16_t esp_ble_conn_adv_data_max_len(void)
{
#if defined(CONFIG_BLE_CONN_MGR_EXTENDED_ADV) && defined(CONFIG_BT_NIMBLE_EXT_ADV_MAX_SIZE)
    return CONFIG_BT_NIMBLE_EXT_ADV_MAX_SIZE;
#else
    return ESP_BLE_CONN_ADV_DATA_MAX_LEN;
#endif
}

#if !defined(CONFIG_BLE_CONN_MGR_EXTENDED_ADV)
static uint8_t esp_ble_conn_legacy_adv_disc_flags(const esp_ble_conn_session_t *conn_session)
{
    uint8_t disc_mode;
    uint8_t flags;

    if (!conn_session) {
        return BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    }

    if (!conn_session->adv_params_set) {
        disc_mode = ESP_BLE_CONN_ADV_DISC_MODE_GEN;
    } else {
        disc_mode = conn_session->adv_params_cfg.disc_mode;
    }

    flags = BLE_HS_ADV_F_BREDR_UNSUP;
    if (disc_mode == ESP_BLE_CONN_ADV_DISC_MODE_GEN) {
        flags |= BLE_HS_ADV_F_DISC_GEN;
    } else if (disc_mode == ESP_BLE_CONN_ADV_DISC_MODE_LTD) {
        flags |= BLE_HS_ADV_F_DISC_LTD;
    }

    return flags;
}

static void esp_ble_conn_legacy_adv_flags_encode(uint8_t *buf, uint8_t flags)
{
    buf[0] = 1 + 1;
    buf[1] = BLE_CONN_DATA_FLAGS;
    buf[2] = flags;
}

static uint16_t esp_ble_conn_legacy_uuid_ad_size(const esp_ble_conn_session_t *conn_session)
{
    if (!conn_session || !conn_session->adv_data_auto_include_uuid) {
        return 0;
    }

    if (conn_session->adv_data_auto_uuid_type == 0 ||
            conn_session->adv_data_auto_uuid_type == BLE_CONN_UUID_TYPE_16) {
        return 4;
    }
    if (conn_session->adv_data_auto_uuid_type == BLE_CONN_UUID_TYPE_128) {
        return 18;
    }

    return 0;
}

static uint16_t esp_ble_conn_legacy_encode_name_ad(uint8_t *buf, const char *name, size_t name_len,
                                                    uint16_t budget)
{
    uint16_t max_payload;
    uint16_t ad_len;
    uint8_t ad_type;

    if (!name || name_len == 0 || budget < 3) {
        return 0;
    }

    max_payload = budget - 2;
    if (name_len <= max_payload) {
        ad_type = BLE_CONN_DATA_NAME_COMPLETE;
        ad_len = (uint16_t)name_len;
    } else if (max_payload == 0) {
        return 0;
    } else {
        ad_type = BLE_CONN_DATA_NAME_SHORTENED;
        ad_len = max_payload;
    }

    if (buf) {
        buf[0] = (uint8_t)(ad_len + 1);
        buf[1] = ad_type;
        memcpy(&buf[2], name, ad_len);
    }

    return (uint16_t)(2 + ad_len);
}

static bool esp_ble_conn_legacy_name_use_scan_rsp_only(const esp_ble_conn_session_t *conn_session,
                                                       size_t name_len)
{
    uint16_t adv_budget;
    uint16_t scan_budget;

    if (!conn_session || name_len == 0) {
        return false;
    }

    adv_budget = BLE_ADV_DATA_LEN_MAX - 3 - esp_ble_conn_legacy_uuid_ad_size(conn_session);
    scan_budget = BLE_SCAN_RSP_DATA_LEN_MAX - (2 + BROADCAST_PARAM_LEN);

    if (adv_budget < 2 || scan_budget < 2) {
        return false;
    }

    if (name_len <= adv_budget - 2) {
        return false;
    }

    return scan_budget > adv_budget;
}

static esp_err_t esp_ble_conn_rebuild_auto_adv_data(esp_ble_conn_session_t *conn_session,
                                                    const char *name_candidate)
{
    esp_nimble_maps_t uuid_data = { 0 };
    const char *name;
    size_t name_len;
    uint16_t budget;
    uint16_t new_len;
    uint8_t flags;
    uint8_t offset;
    uint8_t *new_buf;
    bool name_in_scan_rsp_only;

    if (!conn_session || !conn_session->adv_data_auto_built) {
        return ESP_OK;
    }

    name = name_candidate;
    if (!name && conn_session->device_name) {
        name = (const char *)conn_session->device_name;
    }
    name_len = name ? strlen(name) : 0;
    name_in_scan_rsp_only = esp_ble_conn_legacy_name_use_scan_rsp_only(conn_session, name_len);

    budget = BLE_ADV_DATA_LEN_MAX - 3;

    if (conn_session->adv_data_auto_include_uuid) {
        if (conn_session->adv_data_auto_uuid_type == 0 ||
                conn_session->adv_data_auto_uuid_type == BLE_CONN_UUID_TYPE_16) {
            uuid_data.type = BLE_CONN_DATA_UUID16_ALL;
            uuid_data.length = sizeof(conn_session->adv_data_auto_uuid16);
            uuid_data.value = (uint8_t *)&conn_session->adv_data_auto_uuid16;
        } else if (conn_session->adv_data_auto_uuid_type == BLE_CONN_UUID_TYPE_128) {
            uuid_data.type = BLE_CONN_DATA_UUID128_ALL;
            uuid_data.length = sizeof(conn_session->adv_data_auto_uuid128);
            uuid_data.value = conn_session->adv_data_auto_uuid128;
        } else {
            return ESP_ERR_INVALID_ARG;
        }
        budget -= uuid_data.length + 2;
    }

    new_len = 3;
    if (conn_session->adv_data_auto_include_uuid && uuid_data.value) {
        new_len += uuid_data.length + 2;
    }
    if (name_len > 0 && !name_in_scan_rsp_only) {
        new_len += esp_ble_conn_legacy_encode_name_ad(NULL, name, name_len, budget);
    }

    if (new_len > BLE_ADV_DATA_LEN_MAX) {
        ESP_LOGE(TAG, "Auto advertisement data too long = %d bytes", new_len);
        return ESP_ERR_INVALID_ARG;
    }

    new_buf = (uint8_t *)calloc(1, new_len);
    if (!new_buf) {
        return ESP_ERR_NO_MEM;
    }

    flags = esp_ble_conn_legacy_adv_disc_flags(conn_session);
    esp_ble_conn_legacy_adv_flags_encode(new_buf, flags);
    offset = 3;
    if (conn_session->adv_data_auto_include_uuid && uuid_data.value) {
        new_buf[offset++] = uuid_data.length + 1;
        new_buf[offset++] = uuid_data.type;
        memcpy(&new_buf[offset], uuid_data.value, uuid_data.length);
        offset += uuid_data.length;
    }

    if (name_len > 0 && !name_in_scan_rsp_only) {
        offset += esp_ble_conn_legacy_encode_name_ad(&new_buf[offset], name, name_len, budget);
    }

    if (conn_session->adv_data_buf) {
        free(conn_session->adv_data_buf);
    }
    conn_session->adv_data_buf = new_buf;
    conn_session->adv_data_len = offset;

    return ESP_OK;
}

static esp_err_t esp_ble_conn_rebuild_auto_scan_rsp_data(esp_ble_conn_session_t *conn_session,
                                                         const char *name_candidate)
{
    const char *name;
    size_t name_len;
    uint16_t budget;
    uint16_t name_ad_len;
    uint16_t total_len;
    uint8_t offset;
    uint8_t *new_buf;

    if (!conn_session || !conn_session->adv_rsp_auto_built) {
        return ESP_OK;
    }

    name = name_candidate;
    if (!name && conn_session->device_name) {
        name = (const char *)conn_session->device_name;
    }
    name_len = name ? strlen(name) : 0;

    total_len = 2 + BROADCAST_PARAM_LEN;
    budget = BLE_SCAN_RSP_DATA_LEN_MAX - total_len;
    name_ad_len = 0;
    if (esp_ble_conn_legacy_name_use_scan_rsp_only(conn_session, name_len)) {
        name_ad_len = esp_ble_conn_legacy_encode_name_ad(NULL, name, name_len, budget);
    }
    total_len += name_ad_len;

    if (total_len > BLE_SCAN_RSP_DATA_LEN_MAX) {
        ESP_LOGE(TAG, "Auto scan response data too long = %d bytes", total_len);
        return ESP_ERR_INVALID_ARG;
    }

    new_buf = (uint8_t *)calloc(1, total_len);
    if (!new_buf) {
        return ESP_ERR_NO_MEM;
    }

    offset = 0;
    new_buf[offset++] = BROADCAST_PARAM_LEN + 1;
    new_buf[offset++] = BLE_CONN_DATA_MANUFACTURER_DATA;
    memcpy(&new_buf[offset], conn_session->broadcast_data, BROADCAST_PARAM_LEN);
    offset += BROADCAST_PARAM_LEN;

    if (name_ad_len > 0) {
        offset += esp_ble_conn_legacy_encode_name_ad(&new_buf[offset], name, name_len, budget);
    }

    if (conn_session->adv_rsp_data_buf) {
        free(conn_session->adv_rsp_data_buf);
    }
    conn_session->adv_rsp_data_buf = new_buf;
    conn_session->adv_rsp_data_len = offset;

    return ESP_OK;
}
#else
static esp_err_t esp_ble_conn_rebuild_auto_adv_data(esp_ble_conn_session_t *conn_session,
                                                    const char *name_candidate)
{
    (void)conn_session;
    (void)name_candidate;
    return ESP_OK;
}

static esp_err_t esp_ble_conn_rebuild_auto_scan_rsp_data(esp_ble_conn_session_t *conn_session,
                                                         const char *name_candidate)
{
    (void)conn_session;
    (void)name_candidate;
    return ESP_OK;
}
#endif

static esp_err_t esp_ble_conn_device_name_apply(esp_ble_conn_session_t *conn_session, const char *name,
                                                bool update_gap, bool refresh_adv, bool post_event)
{
    size_t name_len;
    uint8_t *old_name;
    uint8_t *new_name = NULL;
    esp_err_t err = ESP_OK;

    if (!conn_session || !name) {
        return ESP_ERR_INVALID_ARG;
    }

    name_len = strlen(name);
    if (name_len == 0 || name_len > MAX_BLE_DEVNAME_LEN) {
        return ESP_ERR_INVALID_ARG;
    }

    err = esp_ble_conn_rebuild_auto_adv_data(conn_session, name);
    if (err != ESP_OK) {
        return err;
    }

    err = esp_ble_conn_rebuild_auto_scan_rsp_data(conn_session, name);
    if (err != ESP_OK) {
        return err;
    }

    new_name = (uint8_t *)strndup(name, name_len);
    if (!new_name) {
        return ESP_ERR_NO_MEM;
    }

    if (update_gap && conn_session->nimble_initialized) {
        int rc = ble_svc_gap_device_name_set(name);
        if (rc != 0) {
            free(new_name);
            return ESP_FAIL;
        }
    }

    old_name = conn_session->device_name;
    conn_session->device_name = new_name;
    if (old_name) {
        free(old_name);
    }

    if (refresh_adv) {
        err = esp_ble_conn_refresh_adv_if_active(conn_session);
        if (err != ESP_OK) {
            return err;
        }
    }

    if (post_event) {
        esp_ble_conn_event_data_t evt = {0};

        memcpy(evt.device_name_changed.name, name,
               MIN(name_len + 1, sizeof(evt.device_name_changed.name)));
        evt.device_name_changed.name[sizeof(evt.device_name_changed.name) - 1] = '\0';
        esp_event_post(BLE_CONN_MGR_EVENTS, ESP_BLE_CONN_EVENT_DEVICE_NAME_CHANGED,
                       &evt.device_name_changed, sizeof(evt.device_name_changed), portMAX_DELAY);
    }

    return ESP_OK;
}

static void esp_ble_conn_gap_chr_changed(uint16_t uuid)
{
    if (uuid != BLE_SVC_GAP_CHR_UUID16_DEVICE_NAME || !s_conn_session) {
        return;
    }

    const char *name = ble_svc_gap_device_name();
    if (!name || name[0] == '\0') {
        return;
    }

    esp_err_t err = esp_ble_conn_device_name_apply(s_conn_session, name, false, true, true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to apply GAP device name change; err=%s", esp_err_to_name(err));
    }
}

static esp_err_t esp_ble_conn_refresh_adv_if_active(esp_ble_conn_session_t *conn_session)
{
#if defined(CONFIG_BLE_CONN_MGR_ROLE_PERIPHERAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
    int rc;

    if (!conn_session->nimble_initialized || !ble_hs_is_enabled()) {
        return ESP_OK;
    }

#if BLE_CONN_MGR_NIMBLE_USE_EXT_GAP
    if (!ble_gap_ext_adv_active(conn_session->ext_adv_handle)) {
        return ESP_OK;
    }
    rc = ble_gap_ext_adv_stop(conn_session->ext_adv_handle);
#else
    if (!ble_gap_adv_active()) {
        return ESP_OK;
    }
    rc = ble_gap_adv_stop();
#endif
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGW(TAG, "Failed to stop active advertising for data update; rc=%d", rc);
        return ESP_FAIL;
    }

#if BLE_CONN_MGR_NIMBLE_USE_EXT_GAP && defined(CONFIG_BLE_CONN_MGR_PERIODIC_ADV)
    /* A data refresh disabled only the extended set, not its periodic train. */
    if (conn_session->ext_adv_handle == conn_session->adv_params_cfg.adv_handle &&
            !esp_ble_conn_periodic_sync_held(conn_session)) {
        return esp_ble_conn_ext_advertise(conn_session, false);
    }
#endif
    return esp_ble_conn_advertise(conn_session);
#else
    (void)conn_session;
    return ESP_OK;
#endif
}

#if BLE_CONN_MGR_NIMBLE_USE_EXT_GAP && defined(CONFIG_BLE_CONN_MGR_EXTENDED_ADV) && defined(CONFIG_BLE_CONN_MGR_PERIODIC_ADV)
static esp_err_t esp_ble_conn_periodic_adv_data_apply_if_active(esp_ble_conn_session_t *conn_session)
{
    struct os_mbuf *data = NULL;
    int rc;

    if (!conn_session) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!conn_session->nimble_initialized || !ble_hs_is_enabled()) {
        return ESP_OK;
    }
    if (!ble_gap_ext_adv_active(conn_session->ext_adv_handle)) {
        return ESP_OK;
    }
    if (conn_session->per_adv_data_len == 0 || !conn_session->per_adv_data_buf) {
        return ESP_OK;
    }

    data = os_msys_get_pkthdr(conn_session->per_adv_data_len, 0);
    if (!data) {
        ESP_LOGE(TAG, "Allocate memory for periodic adv update error!");
        return ESP_ERR_NO_MEM;
    }

    rc = os_mbuf_append(data, conn_session->per_adv_data_buf, conn_session->per_adv_data_len);
    if (rc) {
        ESP_LOGE(TAG, "Append periodic adv update data error; rc=%d", rc);
        os_mbuf_free_chain(data);
        return ESP_FAIL;
    }

#if MYNEWT_VAL(BLE_PERIODIC_ADV_ENH)
    rc = ble_gap_periodic_adv_set_data(conn_session->ext_adv_handle, data, NULL);
#else
    rc = ble_gap_periodic_adv_set_data(conn_session->ext_adv_handle, data);
#endif
    if (rc != 0) {
        ESP_LOGW(TAG, "Apply periodic adv data update failed; rc=%d", rc);
        return ESP_FAIL;
    }

    return ESP_OK;
}
#endif

esp_err_t esp_ble_conn_adv_data_set(const uint8_t *data, uint16_t len)
{
    esp_ble_conn_session_t *conn_session = s_conn_session;

    if (!conn_session) {
        return ESP_ERR_INVALID_STATE;
    }
    if (len > 0 && !data) {
        return ESP_ERR_INVALID_ARG;
    }
    if (len > esp_ble_conn_adv_data_max_len()) {
        return ESP_ERR_INVALID_ARG;
    }

    if (conn_session->adv_data_buf) {
        free(conn_session->adv_data_buf);
        conn_session->adv_data_buf = NULL;
        conn_session->adv_data_len = 0;
    }
    if (len > 0) {
        conn_session->adv_data_buf = (uint8_t *)calloc(1, len);
        if (!conn_session->adv_data_buf) {
            return ESP_ERR_NO_MEM;
        }
        memcpy(conn_session->adv_data_buf, data, len);
        conn_session->adv_data_len = len;
        conn_session->adv_data_auto_built = false;
    }
    return esp_ble_conn_refresh_adv_if_active(conn_session);
}

esp_err_t esp_ble_conn_device_name_set(const char *name)
{
#if defined(CONFIG_BLE_CONN_MGR_ROLE_PERIPHERAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
    if (!s_conn_session) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!name || name[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_ble_conn_device_name_apply(s_conn_session, name, true, true, true);
#else
    (void)name;
    return ESP_ERR_INVALID_STATE;
#endif
}

esp_err_t esp_ble_conn_scan_rsp_data_set(const uint8_t *data, uint16_t len)
{
    esp_ble_conn_session_t *conn_session = s_conn_session;

    if (!conn_session) {
        return ESP_ERR_INVALID_STATE;
    }
    if (len > 0 && !data) {
        return ESP_ERR_INVALID_ARG;
    }
    if (len > esp_ble_conn_adv_data_max_len()) {
        return ESP_ERR_INVALID_ARG;
    }

    if (conn_session->adv_rsp_data_buf) {
        free(conn_session->adv_rsp_data_buf);
        conn_session->adv_rsp_data_buf = NULL;
        conn_session->adv_rsp_data_len = 0;
    }
    if (len > 0) {
        conn_session->adv_rsp_data_buf = (uint8_t *)calloc(1, len);
        if (!conn_session->adv_rsp_data_buf) {
            return ESP_ERR_NO_MEM;
        }
        memcpy(conn_session->adv_rsp_data_buf, data, len);
        conn_session->adv_rsp_data_len = len;
    }
    conn_session->adv_rsp_auto_built = false;
    return esp_ble_conn_refresh_adv_if_active(conn_session);
}

esp_err_t esp_ble_conn_periodic_adv_data_set(const uint8_t *data, uint16_t len)
{
#if !defined(CONFIG_BLE_CONN_MGR_PERIODIC_ADV)
    (void)data;
    (void)len;
    return ESP_ERR_NOT_SUPPORTED;
#else
    esp_ble_conn_session_t *conn_session = s_conn_session;

    if (!conn_session) {
        return ESP_ERR_INVALID_STATE;
    }
    if (len > 0 && !data) {
        return ESP_ERR_INVALID_ARG;
    }
    if (len > CONFIG_BT_NIMBLE_EXT_ADV_MAX_SIZE) {
        return ESP_ERR_INVALID_ARG;
    }

    if (conn_session->per_adv_data_buf) {
        free(conn_session->per_adv_data_buf);
        conn_session->per_adv_data_buf = NULL;
        conn_session->per_adv_data_len = 0;
    }
    if (len > 0) {
        conn_session->per_adv_data_buf = (uint8_t *)calloc(1, len);
        if (!conn_session->per_adv_data_buf) {
            return ESP_ERR_NO_MEM;
        }
        memcpy(conn_session->per_adv_data_buf, data, len);
        conn_session->per_adv_data_len = len;
    }
#if BLE_CONN_MGR_NIMBLE_USE_EXT_GAP && defined(CONFIG_BLE_CONN_MGR_EXTENDED_ADV) && defined(CONFIG_BLE_CONN_MGR_PERIODIC_ADV)
    return esp_ble_conn_periodic_adv_data_apply_if_active(conn_session);
#else
    return ESP_OK;
#endif
#endif
}

esp_err_t esp_ble_conn_whitelist_sync_bonds(void)
{
    ble_addr_t peer_addrs[CONFIG_BT_NIMBLE_MAX_BONDS];
    int num_peers = 0;

    int rc = ble_store_util_bonded_peers(peer_addrs, &num_peers,
                                         sizeof(peer_addrs) / sizeof(peer_addrs[0]));
    if (rc != 0) {
        ESP_LOGE(TAG, "Failed to read bonded peers; rc=%d", rc);
        return ESP_FAIL;
    }

    rc = ble_gap_wl_set(peer_addrs, (uint8_t)num_peers);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gap_wl_set failed; rc=%d", rc);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Whitelist synced from %d bonded peer(s)", num_peers);
    return ESP_OK;
}

#if defined(CONFIG_BLE_CONN_MGR_PERIODIC_ADV_WITH_RESP)
esp_err_t esp_ble_conn_pawr_params_set(const esp_ble_conn_pawr_params_t *params)
{
#if !MYNEWT_VAL(BLE_PERIODIC_ADV_WITH_RESPONSES) || !defined(CONFIG_BLE_CONN_MGR_PERIODIC_ADV)
    (void)params;
    return ESP_ERR_NOT_SUPPORTED;
#else
    if (!s_conn_session) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!params) {
        return ESP_ERR_INVALID_ARG;
    }
    s_conn_session->pawr_params = *params;
    s_conn_session->pawr_params_set = true;
    return ESP_OK;
#endif
}

esp_err_t esp_ble_conn_pawr_subev_data_set(uint8_t num_subevents, const esp_ble_conn_pawr_subev_data_t *items)
{
#if !MYNEWT_VAL(BLE_PERIODIC_ADV_WITH_RESPONSES) || !defined(CONFIG_BLE_CONN_MGR_PERIODIC_ADV)
    (void)num_subevents;
    (void)items;
    return ESP_ERR_NOT_SUPPORTED;
#else
    struct ble_gap_set_periodic_adv_subev_data_params *params = NULL;
    esp_err_t ret = ESP_OK;
    int rc;
    uint8_t i;

    if (!s_conn_session) {
        return ESP_ERR_INVALID_STATE;
    }
    if (num_subevents == 0 || !items || num_subevents > CONFIG_BLE_CONN_MGR_PAWR_MAX_SUBEV_SET) {
        return ESP_ERR_INVALID_ARG;
    }

    /* Compact out idle slots (no payload and no response listen). Submitting
     * those to HCI is CMD_DISALLOWED on ESP32-C6 and can assert in
     * pawrBcast_hal_sched_subevent. Controller skips unfilled DATA_REQ slots. */
    const esp_ble_conn_pawr_subev_data_t *active[CONFIG_BLE_CONN_MGR_PAWR_MAX_SUBEV_SET];
    uint8_t n_active = 0;
    for (i = 0; i < num_subevents; i++) {
        if (items[i].data_len == 0 && items[i].response_slot_count == 0) {
            continue;
        }
        active[n_active++] = &items[i];
    }
    if (n_active == 0) {
        return ESP_OK;
    }

    params = calloc(n_active, sizeof(*params));
    if (!params) {
        return ESP_ERR_NO_MEM;
    }

    for (i = 0; i < n_active; i++) {
        params[i].subevent = active[i]->subevent;
        params[i].response_slot_start = active[i]->response_slot_start;
        params[i].response_slot_count = active[i]->response_slot_count;
        /* NimBLE's ble_gap_calc_periodic_adv_data_size() uses OS_MBUF_PKTLEN
         * unconditionally; a NULL mbuf Load-faults. Always pass a pkthdr. */
        params[i].data = os_msys_get_pkthdr(active[i]->data_len, 0);
        if (!params[i].data) {
            ret = ESP_ERR_NO_MEM;
            goto cleanup;
        }
        if (active[i]->data_len > 0) {
            if (!active[i]->data) {
                ret = ESP_ERR_INVALID_ARG;
                goto cleanup;
            }
            rc = os_mbuf_append(params[i].data, active[i]->data, active[i]->data_len);
            if (rc != 0) {
                ret = ESP_FAIL;
                goto cleanup;
            }
        }
    }

    /* NimBLE frees params[i].data on return; do not free the mbufs after this call. */
    rc = ble_gap_set_periodic_adv_subev_data(s_conn_session->ext_adv_handle, n_active, params);
    free(params);
    if (rc != 0) {
        ESP_LOGE(TAG, "set periodic adv subev data failed; rc=%d", rc);
        return ESP_FAIL;
    }
    return ESP_OK;

cleanup:
    /* Failures before calling NimBLE still own the mbufs. */
    for (i = 0; i < n_active; i++) {
        if (params[i].data) {
            os_mbuf_free_chain(params[i].data);
            params[i].data = NULL;
        }
    }
    free(params);
    return ret;
#endif
}

esp_err_t esp_ble_conn_pawr_sync_subev(uint16_t sync_handle, uint8_t include_tx_power,
                                       uint8_t num_subevents, const uint8_t *subevents)
{
#if !MYNEWT_VAL(BLE_PERIODIC_ADV_WITH_RESPONSES)
    (void)sync_handle;
    (void)include_tx_power;
    (void)num_subevents;
    (void)subevents;
    return ESP_ERR_NOT_SUPPORTED;
#else
    int rc;

    if (num_subevents == 0 || !subevents) {
        return ESP_ERR_INVALID_ARG;
    }

    rc = ble_gap_periodic_adv_sync_subev(sync_handle, include_tx_power, num_subevents, (uint8_t *)subevents);
    if (rc != 0) {
        ESP_LOGE(TAG, "periodic adv sync subev failed; rc=%d", rc);
        return ESP_FAIL;
    }
    return ESP_OK;
#endif
}

esp_err_t esp_ble_conn_pawr_response_data_set(uint16_t sync_handle,
                                              const esp_ble_conn_pawr_response_params_t *params,
                                              const uint8_t *data, uint16_t len)
{
#if !MYNEWT_VAL(BLE_PERIODIC_ADV_WITH_RESPONSES)
    (void)sync_handle;
    (void)params;
    (void)data;
    (void)len;
    return ESP_ERR_NOT_SUPPORTED;
#else
    struct ble_gap_periodic_adv_response_params rsp_params;
    struct os_mbuf *om = NULL;
    int rc;

    if (!params) {
        return ESP_ERR_INVALID_ARG;
    }
    if (len > 0 && !data) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(&rsp_params, 0, sizeof(rsp_params));
    rsp_params.request_event = params->request_event;
    rsp_params.request_subevent = params->request_subevent;
    rsp_params.response_subevent = params->response_subevent;
    rsp_params.response_slot = params->response_slot;

    if (len > 0) {
        om = os_msys_get_pkthdr(len, 0);
        if (!om) {
            return ESP_ERR_NO_MEM;
        }
        rc = os_mbuf_append(om, data, len);
        if (rc != 0) {
            os_mbuf_free_chain(om);
            return ESP_FAIL;
        }
    }

    /* Caller frees the mbuf; NimBLE only flattens it into the HCI command. */
    rc = ble_gap_periodic_adv_set_response_data(sync_handle, &rsp_params, om);
    if (om) {
        os_mbuf_free_chain(om);
    }
    if (rc != 0) {
        ESP_LOGE(TAG, "set response data failed; rc=%d", rc);
        return ESP_FAIL;
    }
    return ESP_OK;
#endif
}
#endif /* CONFIG_BLE_CONN_MGR_PERIODIC_ADV_WITH_RESP */

#if defined(CONFIG_BLE_CONN_MGR_PERIODIC_SYNC) || defined(CONFIG_BLE_CONN_MGR_PERIODIC_SYNC_TRANSFER)
esp_err_t esp_ble_conn_periodic_sync_create(const uint8_t addr[6], uint8_t addr_type, uint8_t sid,
                                            const esp_ble_conn_periodic_sync_params_t *params)
{
    ble_addr_t peer;
    struct ble_gap_periodic_sync_params sync_params;
    int rc;

    if (!s_conn_session) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!addr) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(&peer, 0, sizeof(peer));
    peer.type = addr_type;
    memcpy(peer.val, addr, 6);

    memset(&sync_params, 0, sizeof(sync_params));
    if (params) {
        sync_params.skip = params->skip;
        sync_params.sync_timeout = params->sync_timeout;
        sync_params.reports_disabled = params->reports_disabled ? 1 : 0;
    } else {
        sync_params.skip = 0;
        sync_params.sync_timeout = 4000;
        sync_params.reports_disabled = 0;
    }

    rc = ble_gap_periodic_adv_sync_create(&peer, sid, &sync_params, esp_ble_conn_gap_event, s_conn_session);
    if (rc != 0) {
        ESP_LOGE(TAG, "periodic sync create failed; rc=%d", rc);
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t esp_ble_conn_periodic_sync_terminate(uint16_t sync_handle)
{
    int rc = ble_gap_periodic_adv_sync_terminate(sync_handle);
    if (rc != 0) {
        ESP_LOGW(TAG, "periodic sync terminate failed; rc=%d", rc);
        return ESP_FAIL;
    }
    if (s_conn_session && s_conn_session->periodic_sync_handle == sync_handle) {
        s_conn_session->periodic_sync_handle = 0;
        s_conn_session->periodic_sync_active = false;
    }
    return ESP_OK;
}

esp_err_t esp_ble_conn_periodic_sync_reporting(uint16_t sync_handle, bool enable)
{
#if MYNEWT_VAL(BLE_PERIODIC_ADV)
#if MYNEWT_VAL(BLE_PERIODIC_ADV_ENH)
    struct ble_gap_periodic_adv_sync_reporting_params params = {0};
    int rc = ble_gap_periodic_adv_sync_reporting(sync_handle, enable, &params);
#else
    int rc = ble_gap_periodic_adv_sync_reporting(sync_handle, enable);
#endif
    if (rc != 0) {
        ESP_LOGW(TAG, "periodic sync reporting failed; rc=%d", rc);
        return ESP_FAIL;
    }
    return ESP_OK;
#else
    (void)sync_handle;
    (void)enable;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}
#endif /* PERIODIC_SYNC || PERIODIC_SYNC_TRANSFER */

#if defined(CONFIG_BLE_CONN_MGR_PERIODIC_SYNC_TRANSFER)
esp_err_t esp_ble_conn_periodic_sync_set_info(uint16_t conn_handle, uint16_t service_data)
{
#if !MYNEWT_VAL(BLE_PERIODIC_ADV_SYNC_TRANSFER)
    (void)conn_handle;
    (void)service_data;
    return ESP_ERR_NOT_SUPPORTED;
#else
    int rc;

    if (!s_conn_session) {
        return ESP_ERR_INVALID_STATE;
    }

    rc = ble_gap_periodic_adv_sync_set_info(s_conn_session->ext_adv_handle, conn_handle, service_data);
    if (rc == BLE_HS_ENOTCONN) {
        /* The peer closed the link first; the caller decides whether that is
         * expected, so do not report it as a failure of this device. */
        ESP_LOGD(TAG, "periodic sync set info: conn=%u is gone", (unsigned)conn_handle);
        return ESP_ERR_NOT_FOUND;
    }
    if (rc != 0) {
        ESP_LOGE(TAG, "periodic sync set info failed; rc=%d", rc);
        return ESP_FAIL;
    }
    return ESP_OK;
#endif
}

esp_err_t esp_ble_conn_periodic_sync_transfer(uint16_t sync_handle, uint16_t conn_handle, uint16_t service_data)
{
#if !MYNEWT_VAL(BLE_PERIODIC_ADV_SYNC_TRANSFER)
    (void)sync_handle;
    (void)conn_handle;
    (void)service_data;
    return ESP_ERR_NOT_SUPPORTED;
#else
    int rc = ble_gap_periodic_adv_sync_transfer(sync_handle, conn_handle, service_data);
    if (rc != 0) {
        ESP_LOGE(TAG, "periodic sync transfer failed; rc=%d", rc);
        return ESP_FAIL;
    }
    return ESP_OK;
#endif
}

esp_err_t esp_ble_conn_periodic_sync_receive(uint16_t conn_handle, const esp_ble_conn_periodic_sync_params_t *params)
{
#if !MYNEWT_VAL(BLE_PERIODIC_ADV_SYNC_TRANSFER)
    (void)conn_handle;
    (void)params;
    return ESP_ERR_NOT_SUPPORTED;
#else
    struct ble_gap_periodic_sync_params sync_params;
    int rc;

    if (!s_conn_session) {
        return ESP_ERR_INVALID_STATE;
    }

    if (!params) {
        rc = ble_gap_periodic_adv_sync_receive(conn_handle, NULL, esp_ble_conn_gap_event, s_conn_session);
    } else {
        memset(&sync_params, 0, sizeof(sync_params));
        sync_params.skip = params->skip;
        sync_params.sync_timeout = params->sync_timeout;
        sync_params.reports_disabled = params->reports_disabled ? 1 : 0;
        rc = ble_gap_periodic_adv_sync_receive(conn_handle, &sync_params, esp_ble_conn_gap_event, s_conn_session);
    }

    if (rc != 0) {
        ESP_LOGE(TAG, "periodic sync receive failed; rc=%d", rc);
        return ESP_FAIL;
    }
    return ESP_OK;
#endif
}
#endif /* CONFIG_BLE_CONN_MGR_PERIODIC_SYNC_TRANSFER */

esp_err_t esp_ble_conn_adv_start(void)
{
#if defined(CONFIG_BLE_CONN_MGR_ROLE_PERIPHERAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
    if (!s_conn_session) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_ble_conn_advertise(s_conn_session);
#else
    return ESP_ERR_INVALID_STATE;
#endif
}

esp_err_t esp_ble_conn_adv_stop(void)
{
#if defined(CONFIG_BLE_CONN_MGR_ROLE_PERIPHERAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
    if (!s_conn_session) {
        return ESP_ERR_INVALID_STATE;
    }
#if BLE_CONN_MGR_NIMBLE_USE_EXT_GAP
    int rc = ble_gap_ext_adv_stop(s_conn_session->ext_adv_handle);
#else
    int rc = ble_gap_adv_stop();
#endif
    if (rc == 0 || rc == BLE_HS_EALREADY) {
        return ESP_OK;
    }
    ESP_LOGW(TAG, "Failed to stop advertising; rc=%d", rc);
    return ESP_FAIL;
#else
    return ESP_ERR_INVALID_STATE;
#endif
}

esp_err_t esp_ble_conn_ext_adv_resume(void)
{
#if BLE_CONN_MGR_NIMBLE_USE_EXT_GAP && defined(CONFIG_BLE_CONN_MGR_EXTENDED_ADV) && \
    (defined(CONFIG_BLE_CONN_MGR_ROLE_PERIPHERAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH))
    if (!s_conn_session || esp_ble_conn_periodic_sync_held(s_conn_session)) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t handle = s_conn_session->ext_adv_handle;
    if (ble_gap_ext_adv_active(handle)) {
        return ESP_OK;
    }
    /* Only toggle LE Set Extended Advertising Enable. The periodic train and
     * the advertising set's parameters, address and data remain intact. */
    int rc = ble_gap_ext_adv_start(handle, 0, 0);
    if (rc != 0) {
        ESP_LOGW(TAG, "Failed to resume extended advertising; rc=%d", rc);
        return ESP_FAIL;
    }
    return ESP_OK;
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t esp_ble_conn_periodic_adv_stop(void)
{
#if BLE_CONN_MGR_NIMBLE_USE_EXT_GAP && defined(CONFIG_BLE_CONN_MGR_EXTENDED_ADV) && defined(CONFIG_BLE_CONN_MGR_PERIODIC_ADV) && \
    (defined(CONFIG_BLE_CONN_MGR_ROLE_PERIPHERAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH))
    if (!s_conn_session) {
        return ESP_ERR_INVALID_STATE;
    }
    int rc = ble_gap_periodic_adv_stop(s_conn_session->ext_adv_handle);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGW(TAG, "Failed to stop periodic advertising; rc=%d", rc);
        return ESP_FAIL;
    }
    return ESP_OK;
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t esp_ble_conn_adv_is_active(bool *out_active)
{
#if defined(CONFIG_BLE_CONN_MGR_ROLE_PERIPHERAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
    if (!s_conn_session) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!out_active) {
        return ESP_ERR_INVALID_ARG;
    }

#if BLE_CONN_MGR_NIMBLE_USE_EXT_GAP
    *out_active = ble_gap_ext_adv_active(s_conn_session->ext_adv_handle) != 0;
#else
    *out_active = ble_gap_adv_active() != 0;
#endif
    return ESP_OK;
#else
    (void)out_active;
    return ESP_ERR_INVALID_STATE;
#endif
}

esp_err_t esp_ble_conn_scan_params_set(const esp_ble_conn_scan_params_t *params)
{
    if (!s_conn_session) {
        return ESP_ERR_INVALID_STATE;
    }
    if (params) {
        s_conn_session->scan_params_cfg = *params;
        s_conn_session->scan_params_set = true;
    } else {
        s_conn_session->scan_params_set = false;
    }
    return ESP_OK;
}

esp_err_t esp_ble_conn_scan_start(void)
{
#if defined(CONFIG_BLE_CONN_MGR_ROLE_CENTRAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
    if (!s_conn_session) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_ble_conn_scan(s_conn_session);
#else
    return ESP_ERR_INVALID_STATE;
#endif
}

esp_err_t esp_ble_conn_scan_stop(void)
{
    if (!s_conn_session) {
        return ESP_ERR_INVALID_STATE;
    }

    int rc = ble_gap_disc_cancel();
    if (rc == 0) {
        return ESP_OK;
    }
    if (rc == BLE_HS_EALREADY) {
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGW(TAG, "Failed to cancel scan; rc=%d", rc);
    return ESP_FAIL;
}

esp_err_t esp_ble_conn_mtu_update(uint16_t conn_handle, uint16_t mtu)
{
    if (conn_handle == BLE_CONN_HANDLE_INVALID || conn_handle > BLE_CONN_HANDLE_MAX ||
            mtu < BLE_ATT_MTU_DFLT || mtu > BLE_ATT_MTU_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    int rc = ble_att_set_preferred_mtu(mtu);
    if (rc != 0) {
        ESP_LOGW(TAG, "ble_att_set_preferred_mtu failed; rc=%d", rc);
        return ESP_FAIL;
    }
#if defined(CONFIG_BLE_CONN_MGR_ROLE_CENTRAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
    rc = ble_gattc_exchange_mtu(conn_handle, NULL, NULL);
    if (rc == BLE_HS_EALREADY) {
        /* The stack starts one exchange per link on connect, so a caller that
         * asks again just rides on it and waits for the same MTU event. */
        ESP_LOGD(TAG, "MTU exchange already running on conn=%u", (unsigned)conn_handle);
        return ESP_OK;
    }
    if (rc != 0) {
        ESP_LOGW(TAG, "ble_gattc_exchange_mtu failed; rc=%d", rc);
        return ESP_FAIL;
    }
#endif
    return ESP_OK;
}

esp_err_t esp_ble_conn_parse_adv_data(const uint8_t *adv_data, uint16_t adv_len, uint8_t ad_type,
                                      const uint8_t **out_data, uint8_t *out_len)
{
    if (!adv_data || adv_len == 0 || !out_data || !out_len) {
        return ESP_ERR_INVALID_ARG;
    }

    uint16_t offset = 0;
    while (offset < adv_len) {
        uint8_t len = adv_data[offset];
        if (len == 0) {
            break;
        }
        if (offset + len >= adv_len) {
            return ESP_ERR_INVALID_ARG;
        }

        uint8_t type = adv_data[offset + 1];
        if (type == ad_type) {
            *out_data = &adv_data[offset + 2];
            *out_len = len - 1;
            return ESP_OK;
        }

        offset += len + 1;
    }

    return ESP_ERR_NOT_FOUND;
}

esp_err_t esp_ble_conn_register_scan_callback(esp_ble_conn_scan_cb_t cb, void *cb_arg)
{
    if (!s_conn_session) {
        return ESP_ERR_INVALID_ARG;
    }

    s_mgr_ctx.scan_cb = cb;
    s_mgr_ctx.scan_cb_arg = cb_arg;
    return ESP_OK;
}

esp_err_t esp_ble_conn_connect(int32_t duration_ms)
{
    esp_ble_conn_session_t  *conn_session = s_conn_session;
    esp_ble_conn_event_ctx_t event_ctx = {.event = ESP_BLE_CONN_EVENT_UNKNOWN};

    if (!conn_session || duration_ms <= 0) {
        return ESP_ERR_INVALID_ARG;
    }

    TickType_t start = xTaskGetTickCount();
    const TickType_t duration_ticks = pdMS_TO_TICKS(duration_ms);
    const TickType_t timeout = duration_ticks ? duration_ticks : 1;
    const TickType_t poll_ticks = pdMS_TO_TICKS(10);

    while (1) {
        TickType_t now = xTaskGetTickCount();
        TickType_t elapsed = now - start;
        if (elapsed >= timeout) {
            break;
        }
        TickType_t remain = timeout - elapsed;
        esp_ble_conn_link_t *link = esp_ble_conn_link_first();

        if (link) {
            if (link->queue && xQueueReceive(link->queue, &event_ctx, remain) == pdTRUE &&
                    event_ctx.event == ESP_BLE_CONN_EVENT_CONNECTED) {
                esp_ble_conn_link_unref(link);
                return ESP_OK;
            }
            esp_ble_conn_link_unref(link);
        } else {
            vTaskDelay(MIN(remain, poll_ticks ? poll_ticks : 1));
        }
    }

    return ESP_ERR_TIMEOUT;
}

esp_err_t esp_ble_conn_disconnect(void)
{
    esp_ble_conn_session_t  *conn_session = s_conn_session;
    esp_ble_conn_link_t *link = NULL;
    esp_ble_conn_event_ctx_t event_ctx = {.event = ESP_BLE_CONN_EVENT_UNKNOWN};
    int rc = 0;

    if (!conn_session) {
        return ESP_ERR_INVALID_ARG;
    }

    link = esp_ble_conn_link_first();
    if (!link) {
        return ESP_ERR_NOT_FOUND;
    }

    rc = ble_gap_terminate(link->conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    if (rc != 0) {
        bool gone = (rc == BLE_HS_ENOTCONN);
        if (gone) {
            ESP_LOGD(TAG, "Terminate: conn_handle=%u is already disconnected",
                     (unsigned)link->conn_handle);
        } else {
            ESP_LOGE(TAG, "Failed to terminate connection; conn_handle=%u, rc=%d",
                     (unsigned)link->conn_handle, rc);
        }
        esp_ble_conn_link_unref(link);
        return gone ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }

    if (link->queue && xQueueReceive(link->queue, &event_ctx, pdMS_TO_TICKS(BLE_CONN_EVENT_WAIT_TIMEOUT_MS)) == pdTRUE &&
            event_ctx.event == ESP_BLE_CONN_EVENT_DISCONNECTED) {
        esp_ble_conn_link_unref(link);
        return ESP_OK;
    }

    esp_ble_conn_link_unref(link);
    return ESP_ERR_TIMEOUT;
}

#if defined(CONFIG_BLE_CONN_MGR_ROLE_CENTRAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
esp_err_t esp_ble_conn_connect_to_addr(const uint8_t peer_addr[6], uint8_t peer_addr_type, int32_t duration_ms)
{
    ble_addr_t addr = {0};

    if (!peer_addr) {
        return ESP_ERR_INVALID_ARG;
    }

    addr.type = peer_addr_type;
    memcpy(addr.val, peer_addr, sizeof(addr.val));
    return esp_ble_conn_do_connect(&addr, duration_ms, 0);
}

esp_err_t esp_ble_conn_connect_to_addr_tracked(const uint8_t peer_addr[6], uint8_t peer_addr_type,
                                              int32_t duration_ms, uint32_t attempt_id)
{
    if (!peer_addr || !attempt_id) {
        return ESP_ERR_INVALID_ARG;
    }
    ble_addr_t addr = { .type = peer_addr_type };
    memcpy(addr.val, peer_addr, sizeof(addr.val));
    return esp_ble_conn_do_connect(&addr, duration_ms, attempt_id);
}

esp_err_t esp_ble_conn_connect_with_synced(const uint8_t peer_addr[6], uint8_t peer_addr_type,
                                           uint8_t subevent, int32_t duration_ms)
{
#if !MYNEWT_VAL(BLE_PERIODIC_ADV_WITH_RESPONSES)
    (void)peer_addr;
    (void)peer_addr_type;
    (void)subevent;
    (void)duration_ms;
    return ESP_ERR_NOT_SUPPORTED;
#else
    ble_addr_t addr = {0};
    esp_ble_conn_link_t *exist_link = NULL;
    int rc;

    if (!peer_addr || !s_conn_session || duration_ms <= 0) {
        return ESP_ERR_INVALID_ARG;
    }

    addr.type = peer_addr_type;
    memcpy(addr.val, peer_addr, sizeof(addr.val));

    if (esp_ble_conn_link_count() >= CONFIG_BLE_CONN_MGR_MAX_CONNECTIONS) {
        ESP_LOGW(TAG, "Reach max connections=%d, skip PAwR connect", CONFIG_BLE_CONN_MGR_MAX_CONNECTIONS);
        return ESP_ERR_INVALID_STATE;
    }

    exist_link = esp_ble_conn_link_find_by_peer_addr(addr.val, addr.type);
    if (exist_link) {
        esp_ble_conn_link_unref(exist_link);
        ESP_LOGD(TAG, "Peer already connected, skip PAwR connect");
        return ESP_ERR_INVALID_STATE;
    }

    /* Same stale-pending reclaim as esp_ble_conn_do_connect(): a lost completion
     * event otherwise occupies the singleton and blocks this PAwR connect. */
    (void)esp_ble_conn_pending_remove_stale();

    if (esp_ble_conn_pending_find(&addr, NULL)) {
        ESP_LOGD(TAG, "Peer already pending, skip PAwR connect");
        return ESP_ERR_INVALID_STATE;
    }

    if (esp_ble_conn_mgr_lock()) {
        if (!SLIST_EMPTY(&s_mgr_ctx.pending_list)) {
            esp_ble_conn_mgr_unlock();
            ESP_LOGW(TAG, "Connection attempt already in progress, skip PAwR connect");
            return ESP_ERR_INVALID_STATE;
        }
        esp_ble_conn_mgr_unlock();
    }

    /* Same as do_connect(): NimBLE returns BLE_HS_EBUSY (15) from
     * ble_gap_connect_with_synced() while discovery is active. ESL AP
     * recovery keeps scan running, so image transfer must cancel it first. */
    rc = ble_gap_disc_cancel();
    if (rc && rc != BLE_HS_EALREADY) {
        ESP_LOGW(TAG, "Failed to cancel scan before PAwR connect; rc=%d", rc);
    }

    xSemaphoreTake(s_mgr_ctx.connect_lock, portMAX_DELAY);
    rc = esp_ble_conn_pending_add(&addr, 0);
    if (rc != ESP_OK) {
        xSemaphoreGive(s_mgr_ctx.connect_lock);
        ESP_LOGW(TAG, "Failed to add pending PAwR connect context");
        return rc;
    }

    rc = ble_gap_connect_with_synced(s_conn_session->own_addr_type,
                                     s_conn_session->ext_adv_handle,
                                     subevent,
                                     &addr,
                                     duration_ms,
                                     BLE_GAP_LE_PHY_1M_MASK,
                                     NULL, NULL, NULL,
                                     esp_ble_conn_gap_event, s_conn_session);
    if (rc) {
        esp_ble_conn_pending_remove(&addr);
    }
    xSemaphoreGive(s_mgr_ctx.connect_lock);
    if (rc) {
        ESP_LOGE(TAG, "PAwR connect_with_synced failed; subevent=%u addr=" MACSTR " rc=%d",
                 (unsigned)subevent, MAC2STR(addr.val), rc);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "PAwR connect_with_synced started handle=%u subevent=%u dur_ms=%d addr=" MACSTR,
             (unsigned)s_conn_session->ext_adv_handle, (unsigned)subevent,
             (int)duration_ms, MAC2STR(addr.val));
    return ESP_OK;
#endif
}

esp_err_t esp_ble_conn_connect_cancel_tracked(uint32_t attempt_id)
{
    if (!attempt_id) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_conn_session) {
        return ESP_ERR_INVALID_STATE;
    }

    /* GAP cancellation is global. No new initiation may slip between retiring
     * the matching pending entry and sending the controller command. */
    xSemaphoreTake(s_mgr_ctx.connect_lock, portMAX_DELAY);
    if (!esp_ble_conn_pending_take(attempt_id, NULL)) {
        xSemaphoreGive(s_mgr_ctx.connect_lock);
        return ESP_ERR_NOT_FOUND;
    }
    int rc = ble_gap_conn_active() ? ble_gap_conn_cancel() : 0;
    xSemaphoreGive(s_mgr_ctx.connect_lock);
    return rc == 0 || rc == BLE_HS_EALREADY ? ESP_OK : ESP_FAIL;
}

esp_err_t esp_ble_conn_connect_cancel(void)
{
    int rc;

    if (!s_conn_session) {
        return ESP_ERR_INVALID_STATE;
    }

    if (s_connect_cancel_sem == NULL) {
        s_connect_cancel_sem = xSemaphoreCreateBinary();
        if (s_connect_cancel_sem == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    (void)xSemaphoreTake(s_connect_cancel_sem, 0);

    if (!ble_gap_conn_active()) {
        /* Procedure may already have ended while BLE_GAP_EVENT_CONNECT is still
         * queued. Leave pending so a late success still runs GATT discovery;
         * a failure event removes it. */
        return ESP_OK;
    }

    s_connect_cancelling = true;
    rc = ble_gap_conn_cancel();
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        s_connect_cancelling = false;
        ESP_LOGW(TAG, "ble_gap_conn_cancel rc=%d; keep pending until CONNECT event", rc);
        return ESP_FAIL;
    }

    if (xSemaphoreTake(s_connect_cancel_sem, pdMS_TO_TICKS(1000)) != pdTRUE) {
        s_connect_cancelling = false;
        /* Controller may still complete the ACL. Pending stays until the
         * CONNECT failure event, or until success so discovery can run. */
        ESP_LOGW(TAG, "GAP connect cancel timed out; keep pending until CONNECT event");
        return ESP_ERR_TIMEOUT;
    }

    ESP_LOGI(TAG, "Cancelled leftover GAP connect");
    return ESP_OK;
}
#else
esp_err_t esp_ble_conn_connect_to_addr_tracked(const uint8_t peer_addr[6], uint8_t peer_addr_type,
                                              int32_t duration_ms, uint32_t attempt_id)
{
    (void)peer_addr;
    (void)peer_addr_type;
    (void)duration_ms;
    (void)attempt_id;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t esp_ble_conn_connect_cancel_tracked(uint32_t attempt_id)
{
    (void)attempt_id;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t esp_ble_conn_connect_to_addr(const uint8_t peer_addr[6], uint8_t peer_addr_type, int32_t duration_ms)
{
    (void)peer_addr;
    (void)peer_addr_type;
    (void)duration_ms;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t esp_ble_conn_connect_with_synced(const uint8_t peer_addr[6], uint8_t peer_addr_type,
                                           uint8_t subevent, int32_t duration_ms)
{
    (void)peer_addr;
    (void)peer_addr_type;
    (void)subevent;
    (void)duration_ms;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t esp_ble_conn_connect_cancel(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}
#endif /* CONFIG_BLE_CONN_MGR_ROLE_CENTRAL || CONFIG_BLE_CONN_MGR_ROLE_BOTH */

esp_err_t esp_ble_conn_disconnect_by_handle(uint16_t conn_handle)
{
    int rc = 0;

    if (conn_handle == BLE_CONN_HANDLE_INVALID || conn_handle > BLE_CONN_HANDLE_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    rc = ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    if (rc == BLE_HS_ENOTCONN) {
        /* Already gone, usually because the peer disconnected first. */
        ESP_LOGD(TAG, "Terminate: conn_handle=%u is already disconnected", (unsigned)conn_handle);
        return ESP_ERR_NOT_FOUND;
    }
    if (rc != 0) {
        ESP_LOGE(TAG, "Failed to terminate connection; conn_handle=%u, rc=%d", (unsigned)conn_handle, rc);
        return ESP_FAIL;
    }

    return ESP_OK;
}

esp_err_t esp_ble_conn_get_conn_handle(uint16_t *out_conn_handle)
{
    if (!out_conn_handle) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_conn_handle = esp_ble_conn_default_conn_handle();
    return ESP_OK;
}

esp_err_t esp_ble_conn_get_conn_handle_by_addr(const uint8_t peer_addr[6], uint8_t peer_addr_type,
                                               uint16_t *out_conn_handle)
{
    esp_ble_conn_link_t *link = NULL;

    if (!peer_addr || !out_conn_handle) {
        return ESP_ERR_INVALID_ARG;
    }

    link = esp_ble_conn_link_find_by_peer_addr(peer_addr, peer_addr_type);
    if (!link) {
        return ESP_ERR_NOT_FOUND;
    }

    *out_conn_handle = link->conn_handle;
    esp_ble_conn_link_unref(link);
    return ESP_OK;
}

esp_err_t esp_ble_conn_get_mtu(uint16_t *out_mtu)
{
    uint16_t conn_handle = 0;

    if (!out_mtu) {
        return ESP_ERR_INVALID_ARG;
    }
    conn_handle = esp_ble_conn_default_conn_handle();
    if (conn_handle == BLE_CONN_HANDLE_INVALID) {
        *out_mtu = 23;   /* Backward-compatible default when no active link */
        return ESP_OK;
    }
    return esp_ble_conn_get_mtu_by_handle(conn_handle, out_mtu);
}

esp_err_t esp_ble_conn_get_mtu_by_handle(uint16_t conn_handle, uint16_t *out_mtu)
{
    esp_ble_conn_link_t *link = NULL;
    uint16_t att_mtu;

    if (!out_mtu || conn_handle == BLE_CONN_HANDLE_INVALID || conn_handle > BLE_CONN_HANDLE_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    link = esp_ble_conn_link_find_by_handle(conn_handle);
    if (!link) {
        return ESP_ERR_NOT_FOUND;
    }

    /* Read the current ATT bearer state instead of keeping a second MTU copy. */
    att_mtu = ble_att_mtu(conn_handle);
    esp_ble_conn_link_unref(link);
    if (att_mtu < BLE_ATT_MTU_DFLT) {
        return ESP_ERR_NOT_FOUND;
    }
    *out_mtu = att_mtu;
    return ESP_OK;
}

esp_err_t esp_ble_conn_get_peer_addr(uint8_t out_addr[6])
{
    uint16_t conn_handle = 0;

    if (!out_addr) {
        return ESP_ERR_INVALID_ARG;
    }
    conn_handle = esp_ble_conn_default_conn_handle();
    if (conn_handle == BLE_CONN_HANDLE_INVALID) {
        return ESP_ERR_NOT_FOUND;
    }
    return esp_ble_conn_get_peer_addr_by_handle(conn_handle, out_addr, NULL);
}

esp_err_t esp_ble_conn_get_peer_addr_by_handle(uint16_t conn_handle, uint8_t out_peer_addr[6],
                                               uint8_t *out_peer_addr_type)
{
    esp_ble_conn_link_t *link = NULL;

    if (conn_handle == BLE_CONN_HANDLE_INVALID || conn_handle > BLE_CONN_HANDLE_MAX || !out_peer_addr) {
        return ESP_ERR_INVALID_ARG;
    }

    link = esp_ble_conn_link_find_by_handle(conn_handle);
    if (!link) {
        return ESP_ERR_NOT_FOUND;
    }

    memcpy(out_peer_addr, link->peer_addr, sizeof(link->peer_addr));
    if (out_peer_addr_type) {
        *out_peer_addr_type = link->peer_addr_type;
    }
    esp_ble_conn_link_unref(link);
    return ESP_OK;
}

esp_err_t esp_ble_conn_get_disconnect_reason(uint16_t *out_reason)
{
    if (!out_reason) {
        return ESP_ERR_INVALID_ARG;
    }

    if (s_last_disconnect_reason == BLE_CONN_DISCONNECT_REASON_INVALID) {
        return ESP_ERR_NOT_FOUND;
    }

    *out_reason = s_last_disconnect_reason;
    return ESP_OK;
}

esp_err_t esp_ble_conn_get_disconnect_reason_by_handle(uint16_t conn_handle, uint16_t *out_reason)
{
    esp_ble_conn_link_t *link = NULL;

    if (!out_reason || conn_handle == BLE_CONN_HANDLE_INVALID || conn_handle > BLE_CONN_HANDLE_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    link = esp_ble_conn_link_find_by_handle(conn_handle);
    if (link && link->disconnect_reason != BLE_CONN_DISCONNECT_REASON_INVALID) {
        *out_reason = link->disconnect_reason;
        esp_ble_conn_link_unref(link);
        return ESP_OK;
    }
    if (link) {
        esp_ble_conn_link_unref(link);
    }

    if (conn_handle == s_last_disconnect_conn_handle &&
        s_last_disconnect_reason != BLE_CONN_DISCONNECT_REASON_INVALID) {
        *out_reason = s_last_disconnect_reason;
        return ESP_OK;
    }

    return ESP_ERR_NOT_FOUND;
}

esp_err_t esp_ble_conn_find_conn_handle_by_peer_addr(const uint8_t peer_addr[6], uint8_t peer_addr_type,
                                                     uint16_t *out_conn_handle)
{
    esp_ble_conn_link_t *link = NULL;

    if (!peer_addr || !out_conn_handle) {
        return ESP_ERR_INVALID_ARG;
    }

    link = esp_ble_conn_link_find_by_peer_addr(peer_addr, peer_addr_type);
    if (!link) {
        return ESP_ERR_NOT_FOUND;
    }

    *out_conn_handle = link->conn_handle;
    esp_ble_conn_link_unref(link);
    return ESP_OK;
}

esp_err_t esp_ble_conn_find_peer_addr_by_conn_handle(uint16_t conn_handle, uint8_t out_peer_addr[6],
                                                     uint8_t *out_peer_addr_type)
{
    return esp_ble_conn_get_peer_addr_by_handle(conn_handle, out_peer_addr, out_peer_addr_type);
}

#if MYNEWT_VAL(BLE_L2CAP_COC_MAX_NUM) >= 1
static SemaphoreHandle_t esp_ble_conn_l2cap_coc_mem_get_lock(void)
{
    if (s_l2cap_coc_mem_lock) {
        return s_l2cap_coc_mem_lock;
    }

    portENTER_CRITICAL(&s_l2cap_coc_mem_lock_mux);
    if (!s_l2cap_coc_mem_lock) {
        s_l2cap_coc_mem_lock = xSemaphoreCreateMutexStatic(&s_l2cap_coc_mem_lock_buf);
    }
    portEXIT_CRITICAL(&s_l2cap_coc_mem_lock_mux);

    return s_l2cap_coc_mem_lock;
}
#endif

esp_err_t esp_ble_conn_l2cap_coc_mem_init(void)
{
#if MYNEWT_VAL(BLE_L2CAP_COC_MAX_NUM) >= 1
    SemaphoreHandle_t lock = esp_ble_conn_l2cap_coc_mem_get_lock();
    if (!lock) {
        ESP_LOGE(TAG, "Failed to create L2CAP CoC memory lock");
        return ESP_FAIL;
    }

    if (xSemaphoreTake(lock, pdMS_TO_TICKS(L2CAP_COC_MEM_LOCK_TIMEOUT_MS)) != pdTRUE) {
        ESP_LOGE(TAG, "Timeout acquiring L2CAP CoC memory lock");
        return ESP_ERR_TIMEOUT;
    }
    if (s_l2cap_coc_mem_inited) {
        xSemaphoreGive(lock);
        return ESP_OK;
    }

    int rc = os_mempool_init(&s_l2cap_coc_mbuf_mempool, L2CAP_COC_BUF_COUNT,
                             L2CAP_COC_MTU, s_l2cap_coc_mem, "coc_sdu_pool");
    if (rc != 0) {
        ESP_LOGE(TAG, "Error in initializing L2CAP CoC memory pool with err code = %d", rc);
        xSemaphoreGive(lock);
        return ESP_FAIL;
    }

    rc = os_mbuf_pool_init(&s_l2cap_coc_os_mbuf_pool, &s_l2cap_coc_mbuf_mempool,
                           L2CAP_COC_MTU, L2CAP_COC_BUF_COUNT);
    if (rc != 0) {
        ESP_LOGE(TAG, "Error in initializing L2CAP CoC mbuf pool with err code = %d", rc);
        os_mempool_clear(&s_l2cap_coc_mbuf_mempool);
        memset(&s_l2cap_coc_mbuf_mempool, 0, sizeof(s_l2cap_coc_mbuf_mempool));
        xSemaphoreGive(lock);
        return ESP_FAIL;
    }

    s_l2cap_coc_mem_inited = true;
    xSemaphoreGive(lock);
    return ESP_OK;
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t esp_ble_conn_l2cap_coc_mem_release(void)
{
#if MYNEWT_VAL(BLE_L2CAP_COC_MAX_NUM) >= 1
    SemaphoreHandle_t lock = esp_ble_conn_l2cap_coc_mem_get_lock();
    if (!lock) {
        return ESP_OK;
    }

    if (xSemaphoreTake(lock, pdMS_TO_TICKS(L2CAP_COC_MEM_LOCK_TIMEOUT_MS)) != pdTRUE) {
        ESP_LOGE(TAG, "Timeout acquiring L2CAP CoC memory lock");
        return ESP_ERR_TIMEOUT;
    }
    if (!s_l2cap_coc_mem_inited) {
        xSemaphoreGive(lock);
        return ESP_OK;
    }

    if (s_conn_session && !SLIST_EMPTY(&s_conn_session->l2cap_coc_cb_list)) {
        ESP_LOGW(TAG, "Cannot release L2CAP CoC memory: active CoC contexts present");
        xSemaphoreGive(lock);
        return ESP_ERR_INVALID_STATE;
    }

    os_mempool_clear(&s_l2cap_coc_mbuf_mempool);
    memset(&s_l2cap_coc_mbuf_mempool, 0, sizeof(s_l2cap_coc_mbuf_mempool));
    memset(&s_l2cap_coc_os_mbuf_pool, 0, sizeof(s_l2cap_coc_os_mbuf_pool));

    s_l2cap_coc_mem_inited = false;
    xSemaphoreGive(lock);

    return ESP_OK;
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t esp_ble_conn_l2cap_coc_accept(uint16_t conn_handle, uint16_t peer_sdu_size,
                                        esp_ble_conn_l2cap_coc_chan_t chan)
{
#if MYNEWT_VAL(BLE_L2CAP_COC_MAX_NUM) >= 1
    struct os_mbuf *sdu_rx = NULL;
    struct ble_l2cap_chan *nimble_chan = (struct ble_l2cap_chan *)chan;

    if (!nimble_chan || conn_handle == BLE_CONN_HANDLE_INVALID || conn_handle > BLE_CONN_HANDLE_MAX ||
        peer_sdu_size < L2CAP_COC_SDU_SIZE_MIN) {
        return ESP_ERR_INVALID_ARG;
    }

    if (!s_l2cap_coc_mem_inited) {
        return ESP_ERR_NO_MEM;
    }

    sdu_rx = os_mbuf_get_pkthdr(&s_l2cap_coc_os_mbuf_pool, 0);
    if (!sdu_rx) {
        return ESP_ERR_NO_MEM;
    }

    int rc = ble_l2cap_recv_ready(nimble_chan, sdu_rx);
    if (rc != 0) {
        os_mbuf_free_chain(sdu_rx);
        ESP_LOGE(TAG, "L2CAP CoC accept failed, rc=%d", rc);
        return ESP_FAIL;
    }

    return ESP_OK;
#else
    (void)conn_handle;
    (void)peer_sdu_size;
    (void)chan;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

#if MYNEWT_VAL(BLE_L2CAP_COC_MAX_NUM) >= 1
static esp_ble_conn_l2cap_coc_cb_ctx_t *esp_ble_conn_l2cap_coc_cb_ctx_create(esp_ble_conn_l2cap_coc_event_cb_t cb,
                                                                            void *cb_arg,
                                                                            uint16_t psm,
                                                                            bool auto_free)
{
    esp_ble_conn_session_t *conn_session = s_conn_session;
    esp_ble_conn_l2cap_coc_cb_ctx_t *ctx = NULL;

    if (!conn_session || !cb) {
        return NULL;
    }

    ctx = (esp_ble_conn_l2cap_coc_cb_ctx_t *)calloc(1, sizeof(esp_ble_conn_l2cap_coc_cb_ctx_t));
    if (!ctx) {
        return NULL;
    }

    ctx->cb = cb;
    ctx->cb_arg = cb_arg;
    ctx->psm = psm;
    ctx->auto_free = auto_free;
    SLIST_INSERT_HEAD(&conn_session->l2cap_coc_cb_list, ctx, next);

    return ctx;
}

static esp_ble_conn_l2cap_coc_cb_ctx_t *esp_ble_conn_l2cap_coc_cb_ctx_find_by_psm(uint16_t psm)
{
    esp_ble_conn_session_t *conn_session = s_conn_session;
    esp_ble_conn_l2cap_coc_cb_ctx_t *ctx = NULL;

    if (!conn_session || psm == 0) {
        return NULL;
    }

    SLIST_FOREACH(ctx, &conn_session->l2cap_coc_cb_list, next) {
        if (ctx->psm == psm) {
            return ctx;
        }
    }

    return NULL;
}

static void esp_ble_conn_l2cap_coc_cb_ctx_remove(esp_ble_conn_l2cap_coc_cb_ctx_t *ctx)
{
    esp_ble_conn_session_t *conn_session = s_conn_session;
    esp_ble_conn_l2cap_coc_cb_ctx_t *cur = NULL;
    esp_ble_conn_l2cap_coc_cb_ctx_t *prev = NULL;

    if (!conn_session || !ctx) {
        return;
    }

    SLIST_FOREACH(cur, &conn_session->l2cap_coc_cb_list, next) {
        if (cur == ctx) {
            break;
        }
        prev = cur;
    }

    if (!cur) {
        return;
    }

    if (prev == NULL) {
        SLIST_REMOVE_HEAD(&conn_session->l2cap_coc_cb_list, next);
    } else {
        SLIST_REMOVE_AFTER(prev, next);
    }

    free(ctx);
}

static int esp_ble_conn_l2cap_coc_event_shim(struct ble_l2cap_event *event, void *arg)
{
    esp_ble_conn_l2cap_coc_cb_ctx_t *ctx = (esp_ble_conn_l2cap_coc_cb_ctx_t *)arg;
    esp_ble_conn_l2cap_coc_event_t evt = { 0 };
    int rc = 0;

    if (!ctx || !ctx->cb || !event) {
        return BLE_HS_EINVAL;
    }

    switch (event->type) {
    case BLE_L2CAP_EVENT_COC_CONNECTED:
        evt.type = ESP_BLE_CONN_L2CAP_COC_EVENT_CONNECTED;
        evt.connect.status = event->connect.status;
        evt.connect.conn_handle = event->connect.conn_handle;
        evt.connect.chan = (esp_ble_conn_l2cap_coc_chan_t)event->connect.chan;
        rc = ctx->cb(&evt, ctx->cb_arg);
        if (ctx->auto_free && event->connect.status) {
            esp_ble_conn_l2cap_coc_cb_ctx_remove(ctx);
        }
        return rc;
    case BLE_L2CAP_EVENT_COC_DISCONNECTED:
        evt.type = ESP_BLE_CONN_L2CAP_COC_EVENT_DISCONNECTED;
        evt.disconnect.conn_handle = event->disconnect.conn_handle;
        evt.disconnect.chan = (esp_ble_conn_l2cap_coc_chan_t)event->disconnect.chan;
        rc = ctx->cb(&evt, ctx->cb_arg);
        if (ctx->auto_free) {
            esp_ble_conn_l2cap_coc_cb_ctx_remove(ctx);
        }
        return rc;
    case BLE_L2CAP_EVENT_COC_ACCEPT:
        evt.type = ESP_BLE_CONN_L2CAP_COC_EVENT_ACCEPT;
        evt.accept.conn_handle = event->accept.conn_handle;
        evt.accept.peer_sdu_size = event->accept.peer_sdu_size;
        evt.accept.chan = (esp_ble_conn_l2cap_coc_chan_t)event->accept.chan;
        return ctx->cb(&evt, ctx->cb_arg);
    case BLE_L2CAP_EVENT_COC_DATA_RECEIVED:
        evt.type = ESP_BLE_CONN_L2CAP_COC_EVENT_DATA_RECEIVED;
        evt.receive.conn_handle = event->receive.conn_handle;
        evt.receive.chan = (esp_ble_conn_l2cap_coc_chan_t)event->receive.chan;
        evt.receive.sdu.len = OS_MBUF_PKTLEN(event->receive.sdu_rx);
        /* Allocate buffer for SDU data. This buffer is managed internally and will be
         * freed immediately after the callback returns. The callback must not save
         * the pointer for later use, otherwise it will become invalid.
         */
        evt.receive.sdu.data = (uint8_t *)malloc(evt.receive.sdu.len);
        if (!evt.receive.sdu.data) {
            ESP_LOGE(TAG, "Error in allocating memory for sdu data");
            /* Free mbuf before returning, as ownership was transferred to this callback */
            os_mbuf_free_chain(event->receive.sdu_rx);
            return BLE_HS_ENOMEM;
        } else {
            os_mbuf_copydata(event->receive.sdu_rx, 0, evt.receive.sdu.len, evt.receive.sdu.data);
        }

        rc = ctx->cb(&evt, ctx->cb_arg);
        os_mbuf_free_chain(event->receive.sdu_rx);
        /* Free the SDU buffer immediately after callback returns. The callback should
         * have copied the data if it needs to use it asynchronously.
         */
        free(evt.receive.sdu.data);
        evt.receive.sdu.data = NULL;
        evt.receive.sdu.len = 0;
        return rc;
    case BLE_L2CAP_EVENT_COC_TX_UNSTALLED:
        evt.type = ESP_BLE_CONN_L2CAP_COC_EVENT_TX_UNSTALLED;
        evt.tx_unstalled.conn_handle = event->tx_unstalled.conn_handle;
        evt.tx_unstalled.chan = (esp_ble_conn_l2cap_coc_chan_t)event->tx_unstalled.chan;
        evt.tx_unstalled.status = event->tx_unstalled.status;
        return ctx->cb(&evt, ctx->cb_arg);
    case BLE_L2CAP_EVENT_COC_RECONFIG_COMPLETED:
        evt.type = ESP_BLE_CONN_L2CAP_COC_EVENT_RECONFIG_COMPLETED;
        evt.reconfigured.status = event->reconfigured.status;
        evt.reconfigured.conn_handle = event->reconfigured.conn_handle;
        evt.reconfigured.chan = (esp_ble_conn_l2cap_coc_chan_t)event->reconfigured.chan;
        return ctx->cb(&evt, ctx->cb_arg);
    case BLE_L2CAP_EVENT_COC_PEER_RECONFIGURED:
        evt.type = ESP_BLE_CONN_L2CAP_COC_EVENT_PEER_RECONFIGURED;
        evt.reconfigured.status = event->reconfigured.status;
        evt.reconfigured.conn_handle = event->reconfigured.conn_handle;
        evt.reconfigured.chan = (esp_ble_conn_l2cap_coc_chan_t)event->reconfigured.chan;
        return ctx->cb(&evt, ctx->cb_arg);
    default:
        return 0;
    }
}
#endif

esp_err_t esp_ble_conn_update_params(uint16_t conn_handle, const esp_ble_conn_params_t *params)
{
    esp_ble_conn_link_t *link = NULL;

    if (!params) {
        return ESP_ERR_INVALID_ARG;
    }
    link = esp_ble_conn_link_find_by_handle(conn_handle);
    if (!link) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_ble_conn_link_unref(link);
    struct ble_gap_upd_params nim_params = {
        .itvl_min = params->itvl_min,
        .itvl_max = params->itvl_max,
        .latency  = params->latency,
        .supervision_timeout = params->supervision_timeout,
        .min_ce_len = params->min_ce_len,
        .max_ce_len = params->max_ce_len,
    };
    int rc = ble_gap_update_params(conn_handle, &nim_params);
    return (rc == 0) ? ESP_OK : ESP_FAIL;
}

esp_err_t esp_ble_conn_get_phy(uint16_t conn_handle, uint8_t *out_tx_phy, uint8_t *out_rx_phy)
{
    if (conn_handle == BLE_CONN_HANDLE_INVALID || conn_handle > BLE_CONN_HANDLE_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!out_tx_phy && !out_rx_phy) {
        return ESP_ERR_INVALID_ARG;
    }

    int rc = ble_gap_read_le_phy(conn_handle, out_tx_phy, out_rx_phy);
    if (rc == 0) {
        return ESP_OK;
    }
    if (rc == BLE_HS_ENOTCONN) {
        return ESP_ERR_NOT_FOUND;
    }
    if (rc == BLE_HS_EINVAL || rc == BLE_ERR_INV_HCI_CMD_PARMS) {
        return ESP_ERR_INVALID_ARG;
    }
    if (rc == BLE_HS_EDISABLED) {
        return ESP_ERR_INVALID_STATE;
    }
    if (rc == BLE_HS_ENOTSUP) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return ESP_FAIL;
}

esp_err_t esp_ble_conn_set_preferred_phy(uint16_t conn_handle, uint8_t tx_phys_mask, uint8_t rx_phys_mask, uint16_t phy_opts)
{
    if (conn_handle == BLE_CONN_HANDLE_INVALID || conn_handle > BLE_CONN_HANDLE_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    int rc = ble_gap_set_prefered_le_phy(conn_handle, tx_phys_mask, rx_phys_mask, phy_opts);
    if (rc == 0) {
        return ESP_OK;
    }
    if (rc == BLE_HS_ENOTCONN) {
        return ESP_ERR_NOT_FOUND;
    }
    if (rc == BLE_HS_EINVAL || rc == BLE_ERR_INV_HCI_CMD_PARMS) {
        return ESP_ERR_INVALID_ARG;
    }
    if (rc == BLE_HS_EDISABLED) {
        return ESP_ERR_INVALID_STATE;
    }
    if (rc == BLE_HS_ENOTSUP) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return ESP_FAIL;
}

esp_err_t esp_ble_conn_set_data_len(uint16_t conn_handle, uint16_t tx_octets, uint16_t tx_time)
{
    if (conn_handle == BLE_CONN_HANDLE_INVALID || conn_handle > BLE_CONN_HANDLE_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    if (tx_octets < BLE_HCI_SET_DATALEN_TX_OCTETS_MIN || tx_octets > BLE_HCI_SET_DATALEN_TX_OCTETS_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    if (tx_time < BLE_HCI_SET_DATALEN_TX_TIME_MIN || tx_time > BLE_HCI_SET_DATALEN_TX_TIME_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    int rc = ble_gap_set_data_len(conn_handle, tx_octets, tx_time);
    if (rc == 0) {
        return ESP_OK;
    }
    if (rc == BLE_HS_ENOTCONN) {
        return ESP_ERR_NOT_FOUND;
    }
    if (rc == BLE_HS_ENOTSUP) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (rc == BLE_HS_EINVAL) {
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_FAIL;
}

esp_err_t esp_ble_conn_set_local_passkey(uint32_t passkey)
{
    if (!s_conn_session) {
        return ESP_ERR_INVALID_STATE;
    }
    if (passkey > 999999) {
        ESP_LOGE(TAG, "Passkey is too large");
        return ESP_ERR_INVALID_ARG;
    } else {
        s_conn_session->local_passkey = passkey;
        return ESP_OK;
    }
}

esp_err_t esp_ble_conn_security_initiate(uint16_t conn_handle)
{
    if (conn_handle == BLE_CONN_HANDLE_INVALID || conn_handle > BLE_CONN_HANDLE_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_pairing_allowed) {
        /* Allow encryption restore for an existing bond only. */
        struct ble_gap_conn_desc desc = {0};
        if (ble_gap_conn_find(conn_handle, &desc) != 0) {
            return ESP_ERR_INVALID_ARG;
        }
#if NIMBLE_BLE_SM
        struct ble_store_key_sec key_sec = {0};
        struct ble_store_value_sec value_sec = {0};
        key_sec.peer_addr = desc.peer_id_addr;
        if (ble_store_read_peer_sec(&key_sec, &value_sec) != 0 || !value_sec.ltk_present) {
            ESP_LOGW(TAG, "security_initiate rejected (pairing not allowed)");
            return ESP_ERR_INVALID_STATE;
        }
#else
        ESP_LOGW(TAG, "security_initiate rejected (pairing not allowed)");
        return ESP_ERR_INVALID_STATE;
#endif
    }
    int rc = ble_gap_security_initiate(conn_handle);
    if (rc == BLE_HS_ENOTCONN) {
        return ESP_ERR_INVALID_ARG;
    }
    if (rc == BLE_HS_ENOTSUP) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return (rc == 0) ? ESP_OK : ESP_FAIL;
}

esp_err_t esp_ble_conn_set_pairing_allowed(bool allowed)
{
    s_pairing_allowed = allowed;
#if NIMBLE_BLE_SM
    if (!allowed) {
        if (!s_sm_sec_lvl_overridden) {
            s_saved_sm_sec_lvl = ble_hs_cfg.sm_sec_lvl;
            s_sm_sec_lvl_overridden = true;
        }
        /*
         * NimBLE rejects Pairing Request when sm_sec_lvl is 1.
         * Existing LTK encryption restore still works.
         */
        ble_hs_cfg.sm_sec_lvl = 1;
    } else if (s_sm_sec_lvl_overridden) {
        ble_hs_cfg.sm_sec_lvl = s_saved_sm_sec_lvl;
        s_sm_sec_lvl_overridden = false;
    }
#endif
    return ESP_OK;
}

esp_err_t esp_ble_conn_get_sec_state(uint16_t conn_handle, bool *encrypted,
                                     bool *authenticated, bool *bonded)
{
    if (conn_handle == BLE_CONN_HANDLE_INVALID || conn_handle > BLE_CONN_HANDLE_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!encrypted && !authenticated && !bonded) {
        return ESP_ERR_INVALID_ARG;
    }

    struct ble_gap_conn_desc desc = {0};
    if (ble_gap_conn_find(conn_handle, &desc) != 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (encrypted) {
        *encrypted = desc.sec_state.encrypted != 0;
    }
    if (authenticated) {
        *authenticated = desc.sec_state.authenticated != 0;
    }
    if (bonded) {
        *bonded = desc.sec_state.bonded != 0;
    }
    return ESP_OK;
}

esp_err_t esp_ble_conn_sm_set_bonding(bool enable)
{
#if NIMBLE_BLE_SM
    ble_hs_cfg.sm_bonding = enable ? 1 : 0;
    return ESP_OK;
#else
    (void)enable;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t esp_ble_conn_delete_bond(const uint8_t peer_addr[6], uint8_t peer_addr_type)
{
    if (!peer_addr) {
        return ESP_ERR_INVALID_ARG;
    }
#if NIMBLE_BLE_SM
    ble_addr_t addr = {
        .type = peer_addr_type,
    };
    memcpy(addr.val, peer_addr, sizeof(addr.val));
    int rc = ble_store_util_delete_peer(&addr);
    return (rc == 0) ? ESP_OK : ESP_FAIL;
#else
    (void)peer_addr_type;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t esp_ble_conn_passkey_reply(uint16_t conn_handle, uint32_t passkey)
{
    if (conn_handle == BLE_CONN_HANDLE_INVALID || conn_handle > BLE_CONN_HANDLE_MAX || passkey > 999999) {
        return ESP_ERR_INVALID_ARG;
    }
    struct ble_sm_io pkey = {
        .action = BLE_SM_IOACT_INPUT,
        .passkey = passkey,
    };
    int rc = ble_sm_inject_io(conn_handle, &pkey);
    if (rc == BLE_HS_ENOTSUP) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return (rc == 0) ? ESP_OK : ESP_FAIL;
}

esp_err_t esp_ble_conn_numcmp_reply(uint16_t conn_handle, bool accept)
{
    if (conn_handle == BLE_CONN_HANDLE_INVALID || conn_handle > BLE_CONN_HANDLE_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    struct ble_sm_io pkey = {
        .action = BLE_SM_IOACT_NUMCMP,
        .numcmp_accept = accept ? 1 : 0,
    };
    int rc = ble_sm_inject_io(conn_handle, &pkey);
    if (rc == BLE_HS_ENOTSUP) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return (rc == 0) ? ESP_OK : ESP_FAIL;
}

esp_err_t esp_ble_conn_sm_oob_flag_set(bool enable)
{
    if (!s_conn_session) {
        return ESP_ERR_INVALID_STATE;
    }
    ble_hs_cfg.sm_oob_data_flag = enable ? 1 : 0;
    return ESP_OK;
}

esp_err_t esp_ble_conn_sc_oob_data_generate(esp_ble_conn_sc_oob_data_t *out)
{
#if MYNEWT_VAL(BLE_SM_SC)
    if (!s_conn_session) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    return (ble_sm_sc_oob_generate_data((struct ble_sm_sc_oob_data *)out) == 0) ? ESP_OK : ESP_FAIL;
#else
    (void)out;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t esp_ble_conn_oob_legacy_tk_reply(uint16_t conn_handle, const uint8_t tk[16])
{
#if NIMBLE_BLE_SM
    if (conn_handle == BLE_CONN_HANDLE_INVALID || conn_handle > BLE_CONN_HANDLE_MAX || !tk) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_conn_session) {
        return ESP_ERR_INVALID_STATE;
    }
    struct ble_sm_io io = {
        .action = BLE_SM_IOACT_OOB,
    };
    memcpy(io.oob, tk, sizeof(io.oob));
    int rc = ble_sm_inject_io(conn_handle, &io);
    if (rc == BLE_HS_ENOTSUP) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (rc == BLE_HS_EINVAL || rc == BLE_HS_ENOENT) {
        return ESP_ERR_INVALID_ARG;
    }
    if (rc == BLE_HS_EALREADY) {
        return ESP_ERR_INVALID_STATE;
    }
    return (rc == 0) ? ESP_OK : ESP_FAIL;
#else
    (void)conn_handle;
    (void)tk;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

#if MYNEWT_VAL(BLE_SM_SC)
/* NimBLE 1.6+ (ESP-IDF >= 5.3): ble_sm_process_result(..., bool tx_fail) */
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 3, 0)
#define ESP_BLE_CONN_SM_PROCESS_RESULT(conn_h, res_ptr) \
    ble_sm_process_result((conn_h), (res_ptr), true)
#else
#define ESP_BLE_CONN_SM_PROCESS_RESULT(conn_h, res_ptr) \
    ble_sm_process_result((conn_h), (res_ptr))
#endif

/**
 * NimBLE ble_sm_inject_io() returns res.app_status after ble_sm_process_result(), which stays 0 when
 * LE SC OOB preconditions fail (res.sm_err = BLE_SM_ERR_OOB only). Mirror that failure path so the
 * application does not treat the reply as accepted.
 *
 * @return ESP_OK to continue with ble_sm_inject_io(); ESP_FAIL if pairing was aborted with Pairing Failed.
 */
static esp_err_t esp_ble_conn_sc_oob_preflight(uint16_t conn_handle, bool have_local, bool have_remote)
{
    struct ble_sm_proc *proc;
    struct ble_sm_result res_fail;

    ble_hs_lock();
    proc = ble_sm_proc_find(conn_handle, BLE_SM_PROC_STATE_NONE, -1, NULL);
    if (proc == NULL || (proc->flags & BLE_SM_PROC_F_IO_INJECTED) ||
        ble_sm_ioact_state(BLE_SM_IOACT_OOB_SC) != proc->state) {
        ble_hs_unlock();
        return ESP_OK;
    }
    if (ble_sm_sc_oob_data_check(proc, have_local, have_remote)) {
        ble_hs_unlock();
        return ESP_OK;
    }

    memset(&res_fail, 0, sizeof(res_fail));
    res_fail.sm_err = BLE_SM_ERR_OOB;
    ble_hs_unlock();
    ESP_BLE_CONN_SM_PROCESS_RESULT(conn_handle, &res_fail);
    ESP_LOGW(TAG, "SC OOB reply rejected (data does not match pairing OOB expectations)");
    return ESP_FAIL;
}
#undef ESP_BLE_CONN_SM_PROCESS_RESULT
#endif

esp_err_t esp_ble_conn_sc_oob_reply(uint16_t conn_handle,
                                    const esp_ble_conn_sc_oob_data_t *local,
                                    const esp_ble_conn_sc_oob_data_t *remote)
{
#if MYNEWT_VAL(BLE_SM_SC)
    esp_ble_conn_link_t *link = NULL;
    struct ble_sm_io io = {
        .action = BLE_SM_IOACT_OOB_SC,
    };
    struct ble_sm_sc_oob_data *plocal = NULL;
    struct ble_sm_sc_oob_data *premote = NULL;
    esp_err_t pre_rc;

    if (conn_handle == BLE_CONN_HANDLE_INVALID || conn_handle > BLE_CONN_HANDLE_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_conn_session) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!local && !remote) {
        return ESP_ERR_INVALID_ARG;
    }
    link = esp_ble_conn_link_find_by_handle(conn_handle);
    if (!link) {
        return ESP_ERR_INVALID_ARG;
    }

    pre_rc = esp_ble_conn_sc_oob_preflight(conn_handle, local != NULL, remote != NULL);
    if (pre_rc != ESP_OK) {
        esp_ble_conn_link_unref(link);
        return pre_rc;
    }

    if (local) {
        memcpy(&link->sc_oob_local_store, local, sizeof(link->sc_oob_local_store));
        plocal = &link->sc_oob_local_store;
    }
    if (remote) {
        memcpy(&link->sc_oob_remote_store, remote, sizeof(link->sc_oob_remote_store));
        premote = &link->sc_oob_remote_store;
    }
    io.oob_sc_data.local = plocal;
    io.oob_sc_data.remote = premote;

    int rc = ble_sm_inject_io(conn_handle, &io);
    esp_ble_conn_link_unref(link);
    if (rc == BLE_HS_ENOTSUP) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (rc == BLE_HS_EINVAL || rc == BLE_HS_ENOENT) {
        return ESP_ERR_INVALID_ARG;
    }
    if (rc == BLE_HS_EALREADY) {
        return ESP_ERR_INVALID_STATE;
    }
    if (rc == BLE_HS_SM_US_ERR(BLE_SM_ERR_OOB)) {
        return ESP_FAIL;
    }
    return (rc == 0) ? ESP_OK : ESP_FAIL;
#else
    (void)conn_handle;
    (void)local;
    (void)remote;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t esp_ble_conn_l2cap_coc_create_server(uint16_t psm, uint16_t mtu,
                                               esp_ble_conn_l2cap_coc_event_cb_t cb,
                                               void *cb_arg)
{
#if MYNEWT_VAL(BLE_L2CAP_COC_MAX_NUM) >= 1
    esp_ble_conn_l2cap_coc_cb_ctx_t *ctx = NULL;

    if (!cb || psm < L2CAP_COC_PSM_MIN || psm > L2CAP_COC_PSM_MAX ||
        mtu < L2CAP_COC_MTU_MIN || mtu > L2CAP_COC_MTU_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    ctx = esp_ble_conn_l2cap_coc_cb_ctx_find_by_psm(psm);
    if (ctx) {
        return ESP_OK;
    }

    ctx = esp_ble_conn_l2cap_coc_cb_ctx_create(cb, cb_arg, psm, false);
    if (!ctx) {
        return ESP_ERR_NO_MEM;
    }

    int rc = ble_l2cap_create_server(psm, mtu, esp_ble_conn_l2cap_coc_event_shim, ctx);
    if (rc != 0) {
        esp_ble_conn_l2cap_coc_cb_ctx_remove(ctx);
        ESP_LOGE(TAG, "L2CAP CoC create server failed, rc=%d", rc);
        return ESP_FAIL;
    }

    return ESP_OK;
#else
    (void)psm;
    (void)mtu;
    (void)cb;
    (void)cb_arg;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t esp_ble_conn_l2cap_coc_connect(uint16_t conn_handle, uint16_t psm, uint16_t mtu,
                                         uint16_t sdu_size,
                                         esp_ble_conn_l2cap_coc_event_cb_t cb,
                                         void *cb_arg)
{
#if MYNEWT_VAL(BLE_L2CAP_COC_MAX_NUM) >= 1
    struct os_mbuf *sdu_rx = NULL;
    esp_ble_conn_l2cap_coc_cb_ctx_t *ctx = NULL;
    esp_ble_conn_link_t *link = NULL;

    if (!s_conn_session || !cb ||
        conn_handle == BLE_CONN_HANDLE_INVALID || conn_handle > BLE_CONN_HANDLE_MAX ||
        psm < L2CAP_COC_PSM_MIN || psm > L2CAP_COC_PSM_MAX ||
        mtu < L2CAP_COC_MTU_MIN || mtu > L2CAP_COC_MTU_MAX ||
        sdu_size < L2CAP_COC_SDU_SIZE_MIN) {
        return ESP_ERR_INVALID_ARG;
    }

    link = esp_ble_conn_link_find_by_handle(conn_handle);
    if (!link) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_ble_conn_link_unref(link);

    if (!s_l2cap_coc_mem_inited) {
        return ESP_ERR_NO_MEM;
    }

    sdu_rx = os_mbuf_get_pkthdr(&s_l2cap_coc_os_mbuf_pool, 0);
    if (!sdu_rx) {
        return ESP_ERR_NO_MEM;
    }

    ctx = esp_ble_conn_l2cap_coc_cb_ctx_create(cb, cb_arg, psm, true);
    if (!ctx) {
        os_mbuf_free_chain(sdu_rx);
        return ESP_ERR_NO_MEM;
    }

    int rc = ble_l2cap_connect(conn_handle, psm, mtu, sdu_rx,
                               esp_ble_conn_l2cap_coc_event_shim, ctx);
    if (rc != 0) {
        os_mbuf_free_chain(sdu_rx);
        esp_ble_conn_l2cap_coc_cb_ctx_remove(ctx);
        ESP_LOGE(TAG, "L2CAP CoC connect failed, rc=%d", rc);
        return ESP_FAIL;
    }

    return ESP_OK;
#else
    (void)conn_handle;
    (void)psm;
    (void)mtu;
    (void)sdu_size;
    (void)cb;
    (void)cb_arg;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t esp_ble_conn_l2cap_coc_send(esp_ble_conn_l2cap_coc_chan_t chan,
                                      const esp_ble_conn_l2cap_coc_sdu_t *sdu)
{
#if MYNEWT_VAL(BLE_L2CAP_COC_MAX_NUM) >= 1
    struct os_mbuf *sdu_tx = NULL;
    struct ble_l2cap_chan *nimble_chan = (struct ble_l2cap_chan *)chan;

    if (!nimble_chan || !sdu || !sdu->data || sdu->len == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    if (!s_l2cap_coc_mem_inited) {
        ESP_LOGE(TAG, "L2CAP CoC memory pool not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    /* Allocate mbuf from the L2CAP CoC memory pool for sending data */
    sdu_tx = os_mbuf_get_pkthdr(&s_l2cap_coc_os_mbuf_pool, 0);
    if (!sdu_tx) {
        ESP_LOGW(TAG, "Failed to allocate mbuf, pool may be exhausted");
        return ESP_ERR_NO_MEM;
    }

    /* Append data to mbuf */
    int rc = os_mbuf_append(sdu_tx, sdu->data, sdu->len);
    if (rc != 0) {
        ESP_LOGE(TAG, "Failed to append data to mbuf, rc=%d", rc);
        os_mbuf_free_chain(sdu_tx);
        return ESP_ERR_NO_MEM;
    }

    /* ble_l2cap_send() rejects an oversized or overlapping SDU before taking
     * it; in every other outcome the SDU is stored in the channel and NimBLE
     * owns the buffer, freeing it once the last fragment goes out or on its
     * own error path. Freeing it here in those cases is a double free. */
    rc = ble_l2cap_send(nimble_chan, sdu_tx);
    if (rc != 0 && rc != BLE_HS_ESTALLED) {
        ESP_LOGE(TAG, "L2CAP CoC send rejected, rc=%d len=%u", rc, sdu->len);
        os_mbuf_free_chain(sdu_tx);
        return (rc == BLE_HS_EBADDATA) ? ESP_ERR_INVALID_SIZE : ESP_ERR_INVALID_STATE;
    }

    if (rc == BLE_HS_ESTALLED) {
        /* Queued and partially sent; the rest follows once the peer grants
         * credits, ending with ESP_BLE_CONN_L2CAP_COC_EVENT_TX_UNSTALLED. */
        ESP_LOGD(TAG, "L2CAP CoC stalled, SDU queued until credits arrive");
        return ESP_ERR_NOT_FINISHED;
    }

    if (rc != 0) {
        ESP_LOGE(TAG, "L2CAP CoC send failed, rc=%d", rc);
        return ESP_FAIL;
    }

    return ESP_OK;
#else
    (void)chan;
    (void)sdu;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t esp_ble_conn_l2cap_coc_recv_ready(esp_ble_conn_l2cap_coc_chan_t chan,
                                            uint16_t sdu_size)
{
#if MYNEWT_VAL(BLE_L2CAP_COC_MAX_NUM) >= 1
    struct os_mbuf *sdu_rx = NULL;
    struct ble_l2cap_chan *nimble_chan = (struct ble_l2cap_chan *)chan;

    if (!nimble_chan || sdu_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    if (!s_l2cap_coc_mem_inited) {
        return ESP_ERR_NO_MEM;
    }

    sdu_rx = os_mbuf_get_pkthdr(&s_l2cap_coc_os_mbuf_pool, 0);
    if (!sdu_rx) {
        return ESP_ERR_NO_MEM;
    }

    int rc = ble_l2cap_recv_ready(nimble_chan, sdu_rx);
    if (rc != 0) {
        os_mbuf_free_chain(sdu_rx);
        ESP_LOGE(TAG, "L2CAP CoC recv ready failed, rc=%d", rc);
        return ESP_FAIL;
    }

    return ESP_OK;
#else
    (void)chan;
    (void)sdu_size;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t esp_ble_conn_l2cap_coc_disconnect(esp_ble_conn_l2cap_coc_chan_t chan)
{
#if MYNEWT_VAL(BLE_L2CAP_COC_MAX_NUM) >= 1
    struct ble_l2cap_chan *nimble_chan = (struct ble_l2cap_chan *)chan;

    if (!nimble_chan) {
        return ESP_ERR_INVALID_ARG;
    }

    int rc = ble_l2cap_disconnect(nimble_chan);
    if (rc != 0) {
        ESP_LOGE(TAG, "L2CAP CoC disconnect failed, rc=%d", rc);
        return ESP_FAIL;
    }
    return ESP_OK;
#else
    (void)chan;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t esp_ble_conn_l2cap_coc_get_chan_info(esp_ble_conn_l2cap_coc_chan_t chan,
                                               esp_ble_conn_l2cap_coc_chan_info_t *chan_info)
{
#if MYNEWT_VAL(BLE_L2CAP_COC_MAX_NUM) >= 1
    struct ble_l2cap_chan_info nimble_info;
    struct ble_l2cap_chan *nimble_chan = (struct ble_l2cap_chan *)chan;

    if (!nimble_chan || !chan_info) {
        return ESP_ERR_INVALID_ARG;
    }

    int rc = ble_l2cap_get_chan_info(nimble_chan, &nimble_info);
    if (rc != 0) {
        ESP_LOGE(TAG, "L2CAP CoC get channel info failed, rc=%d", rc);
        return ESP_FAIL;
    }

    chan_info->scid = nimble_info.scid;
    chan_info->dcid = nimble_info.dcid;
    chan_info->our_l2cap_mtu = nimble_info.our_l2cap_mtu;
    chan_info->peer_l2cap_mtu = nimble_info.peer_l2cap_mtu;
    chan_info->psm = nimble_info.psm;
    chan_info->our_coc_mtu = nimble_info.our_coc_mtu;
    chan_info->peer_coc_mtu = nimble_info.peer_coc_mtu;

    return ESP_OK;
#else
    (void)chan;
    (void)chan_info;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t esp_ble_conn_notify(const esp_ble_conn_data_t *inbuff)
{
    if (!inbuff) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_ble_conn_notify_by_handle(esp_ble_conn_resolve_data_conn_handle(inbuff), inbuff);
}

esp_err_t esp_ble_conn_notify_by_handle(uint16_t conn_handle, const esp_ble_conn_data_t *inbuff)
{
    esp_err_t rc = ESP_OK;
    attr_mbuf_t *attr_mbuf = NULL;
    struct os_mbuf *om = NULL;
    esp_ble_conn_link_t *link = NULL;
    esp_ble_conn_session_t *conn_session = s_conn_session;

    if (!conn_session || !inbuff || conn_handle == BLE_CONN_HANDLE_INVALID || conn_handle > BLE_CONN_HANDLE_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    if (inbuff->write_conn_id != BLE_CONN_HANDLE_INVALID &&
        !(inbuff->write_conn_id == 0 && conn_handle != 0) &&
        inbuff->write_conn_id != conn_handle) {
        ESP_LOGD(TAG, "conn_handle (%u) overrides inbuff->write_conn_id (%u)", (unsigned)conn_handle, (unsigned)inbuff->write_conn_id);
    }

    link = esp_ble_conn_link_find_by_handle(conn_handle);
    if (!link) {
        return ESP_ERR_INVALID_ARG;
    }

    /* Notifications are sent from the local GATT database. */
    attr_mbuf = esp_ble_conn_find_attr_with_uuid(BLE_CONN_ATTR_LOCAL_CONN, inbuff->type, inbuff->uuid);
    if (!attr_mbuf) {
        esp_ble_conn_link_unref(link);
        return ESP_ERR_INVALID_ARG;
    }

    om = ble_hs_mbuf_from_flat(inbuff->data, inbuff->data_len);
    if (!om) {
        ESP_LOGE(TAG, "Failed to allocate mbuf for notify");
        esp_ble_conn_link_unref(link);
        return ESP_ERR_NO_MEM;
    }

    if (!esp_ble_conn_link_op_begin(link)) {
        os_mbuf_free_chain(om);
        esp_ble_conn_link_unref(link);
        return ESP_ERR_TIMEOUT;
    }

    rc = ble_gatts_notify_custom(conn_handle, attr_mbuf->attr_handle, om);
    if (!rc) {
        ESP_LOGD(TAG, "Notify sent, attr_handle = %d", attr_mbuf->attr_handle);
        rc = (xSemaphoreTake(link->semaphore, pdMS_TO_TICKS(CONFIG_BLE_CONN_MGR_WAIT_DURATION * 1000)) != pdPASS) ? ESP_ERR_TIMEOUT : ESP_OK;
    } else {
        ESP_LOGE(TAG, "Error in sending notify, rc = %d", rc);
    }

    esp_ble_conn_link_op_end(link);
    esp_ble_conn_link_unref(link);
    return rc;
}

static esp_err_t esp_ble_conn_tx_by_attr(uint16_t conn_handle, uint16_t attr_handle,
                                         const uint8_t *data, uint16_t data_len, bool indicate)
{
    esp_err_t rc = ESP_OK;
    struct os_mbuf *om = NULL;
    esp_ble_conn_link_t *link = NULL;
    esp_ble_conn_session_t *conn_session = s_conn_session;

    if (!conn_session || attr_handle == 0 ||
        conn_handle == BLE_CONN_HANDLE_INVALID || conn_handle > BLE_CONN_HANDLE_MAX ||
        (data_len > 0 && !data)) {
        return ESP_ERR_INVALID_ARG;
    }

    link = esp_ble_conn_link_find_by_handle(conn_handle);
    if (!link) {
        return ESP_ERR_INVALID_ARG;
    }

    while (xSemaphoreTake(link->semaphore, 0) == pdPASS) {}
    link->last_notify_rc = ESP_OK;

    om = ble_hs_mbuf_from_flat(data, data_len);
    if (!om) {
        ESP_LOGE(TAG, "Failed to allocate mbuf for %s", indicate ? "indicate" : "notify");
        esp_ble_conn_link_unref(link);
        return ESP_ERR_NO_MEM;
    }

    if (indicate) {
        rc = ble_gatts_indicate_custom(conn_handle, attr_handle, om);
    } else {
        rc = ble_gatts_notify_custom(conn_handle, attr_handle, om);
    }

    if (!rc) {
        ESP_LOGD(TAG, "%s sent, attr_handle = %d", indicate ? "Indicate" : "Notify", attr_handle);
        if (xSemaphoreTake(link->semaphore, pdMS_TO_TICKS(CONFIG_BLE_CONN_MGR_WAIT_DURATION * 1000)) != pdPASS) {
            rc = ESP_ERR_TIMEOUT;
        } else if (indicate) {
            rc = link->last_notify_rc;
        } else {
            rc = ESP_OK;
        }
    } else {
        ESP_LOGE(TAG, "Error in sending %s, rc = %d", indicate ? "indicate" : "notify", rc);
    }

    esp_ble_conn_link_unref(link);
    return rc;
}

esp_err_t esp_ble_conn_notify_by_attr_handle(uint16_t conn_handle, uint16_t attr_handle,
                                      const uint8_t *data, uint16_t data_len)
{
    return esp_ble_conn_tx_by_attr(conn_handle, attr_handle, data, data_len, false);
}

esp_err_t esp_ble_conn_indicate_by_attr_handle(uint16_t conn_handle, uint16_t attr_handle,
                                        const uint8_t *data, uint16_t data_len)
{
    return esp_ble_conn_tx_by_attr(conn_handle, attr_handle, data, data_len, true);
}

esp_err_t esp_ble_conn_read(esp_ble_conn_data_t *inbuff)
{
    if (!inbuff) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_ble_conn_read_by_handle(esp_ble_conn_resolve_data_conn_handle(inbuff), inbuff);
}

esp_err_t esp_ble_conn_read_by_handle(uint16_t conn_handle, esp_ble_conn_data_t *inbuff)
{
    esp_err_t rc = ESP_OK;

    ble_uuid_t *ble_uuid = NULL;
    ble_uuid_any_t uuid_any;
    char buf[BLE_UUID_STR_LEN];

    attr_mbuf_t *attr_mbuf = NULL;
    esp_ble_conn_link_t *link = NULL;
    esp_ble_conn_session_t  *conn_session = s_conn_session;
    uint16_t attr_owner = BLE_CONN_HANDLE_INVALID;

    if (!conn_session || !inbuff || conn_handle == BLE_CONN_HANDLE_INVALID || conn_handle > BLE_CONN_HANDLE_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    link = esp_ble_conn_link_find_by_handle(conn_handle);
    if (!link) {
        return ESP_ERR_INVALID_ARG;
    }

    switch (inbuff->type) {
        case BLE_CONN_UUID_TYPE_16:
            ble_uuid_init_from_buf(&uuid_any, &inbuff->uuid.uuid16, 2);
            ble_uuid = (ble_uuid_t *)&uuid_any.u16;
            break;
        case BLE_CONN_UUID_TYPE_32:
            ble_uuid_init_from_buf(&uuid_any, &inbuff->uuid.uuid32, 4);
            ble_uuid = (ble_uuid_t *)&uuid_any.u32;
            break;
        case BLE_CONN_UUID_TYPE_128:
            ble_uuid_init_from_buf(&uuid_any, inbuff->uuid.uuid128, BLE_UUID128_VAL_LEN);
            ble_uuid = (ble_uuid_t *)&uuid_any.u128;
            break;
        default:
            ESP_LOGE(TAG, "Unsupported UUID type %d in read", inbuff->type);
            esp_ble_conn_link_unref(link);
            return ESP_ERR_INVALID_ARG;
    }

    if (!esp_ble_conn_link_op_begin(link)) {
        esp_ble_conn_link_unref(link);
        return ESP_ERR_TIMEOUT;
    }
    link->last_read_rc = ESP_OK;

#if defined(CONFIG_BLE_CONN_MGR_ROLE_CENTRAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
    svc_uuid_t *svc = NULL;
    chr_uuid_t *chr = NULL;
    uint16_t chr_val_handle = 0;

    if (!esp_ble_conn_gatt_lock()) {
        esp_ble_conn_link_op_end(link);
        esp_ble_conn_link_unref(link);
        return ESP_ERR_TIMEOUT;
    }
    SLIST_FOREACH(svc, &conn_session->uuid_list, next) {
        if (svc->conn_handle != conn_handle) {
            continue;
        }
        chr = esp_ble_conn_chr_find_uuid(conn_session, conn_handle, &svc->gatt_svc.uuid.u, ble_uuid);
        if (chr) {
            chr_val_handle = chr->chr.val_handle;
            break;
        }
    }
    esp_ble_conn_gatt_unlock();

    if (chr_val_handle == 0) {
        ESP_LOGE(TAG, "Incorrect uuid %s in read", ble_uuid_to_str(ble_uuid, buf));
        esp_ble_conn_link_op_end(link);
        esp_ble_conn_link_unref(link);
        return ESP_ERR_INVALID_ARG;
    }

    attr_owner = conn_handle;
    rc = ble_gattc_read(conn_handle, chr_val_handle, esp_ble_conn_on_read, conn_session);
    if (rc) {
        ESP_LOGE(TAG, "Error in reading data, rc = %d", rc);
        esp_ble_conn_link_op_end(link);
        esp_ble_conn_link_unref(link);
        return rc;
    }

    if (xSemaphoreTake(link->semaphore, pdMS_TO_TICKS(CONFIG_BLE_CONN_MGR_WAIT_DURATION * 1000)) != pdPASS) {
        esp_ble_conn_link_op_end(link);
        esp_ble_conn_link_unref(link);
        return ESP_ERR_TIMEOUT;
    }
    if (link->last_read_rc != ESP_OK) {
        esp_err_t read_rc = link->last_read_rc;
        esp_ble_conn_link_op_end(link);
        esp_ble_conn_link_unref(link);
        return read_rc;
    }
#endif
    if (!esp_ble_conn_gatt_lock()) {
        esp_ble_conn_link_op_end(link);
        esp_ble_conn_link_unref(link);
        return ESP_ERR_TIMEOUT;
    }

    attr_mbuf = esp_ble_conn_find_attr_with_uuid(attr_owner, inbuff->type, inbuff->uuid);
    if (!attr_mbuf) {
        esp_ble_conn_gatt_unlock();
        ESP_LOGE(TAG, "No cached value for uuid %s after read", ble_uuid_to_str(ble_uuid, buf));
        esp_ble_conn_link_op_end(link);
        esp_ble_conn_link_unref(link);
        return ESP_ERR_INVALID_STATE;
    }

    if (attr_mbuf->outlen > 0 && !attr_mbuf->outbuf) {
        esp_ble_conn_gatt_unlock();
        esp_ble_conn_link_op_end(link);
        esp_ble_conn_link_unref(link);
        return ESP_ERR_INVALID_ARG;
    }

    /* data == NULL keeps the historical borrowed-pointer contract: return the
     * cache entry under the connection lock. Callers must not free() it; the
     * pointer becomes invalid after disconnect purge, another read that
     * replaces the cache, or deinit. Caller-owned buffers receive a bounded copy. */
    if (!inbuff->data) {
        inbuff->data = attr_mbuf->outbuf;
        inbuff->data_len = attr_mbuf->outlen;
    } else {
        inbuff->data_len = MIN(attr_mbuf->outlen, inbuff->data_len);
        if (inbuff->data_len > 0) {
            memcpy(inbuff->data, attr_mbuf->outbuf, inbuff->data_len);
        }
    }
    esp_ble_conn_gatt_unlock();

    esp_ble_conn_link_op_end(link);
    esp_ble_conn_link_unref(link);
    return rc;
}

esp_err_t esp_ble_conn_write(const esp_ble_conn_data_t *inbuff)
{
    if (!inbuff) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_ble_conn_write_by_handle(esp_ble_conn_resolve_data_conn_handle(inbuff), inbuff);
}

esp_err_t esp_ble_conn_write_by_handle(uint16_t conn_handle, const esp_ble_conn_data_t *inbuff)
{
    esp_err_t rc = ESP_OK;

    ble_uuid_t *ble_uuid = NULL;
    ble_uuid_any_t uuid_any;
    char buf[BLE_UUID_STR_LEN];
    uint16_t chr_val_handle = 0;
    struct os_mbuf *om = NULL;
    esp_ble_conn_link_t *link = NULL;
    esp_ble_conn_session_t *conn_session = s_conn_session;

    if (!conn_session || !inbuff || conn_handle == BLE_CONN_HANDLE_INVALID || conn_handle > BLE_CONN_HANDLE_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    link = esp_ble_conn_link_find_by_handle(conn_handle);
    if (!link) {
        return ESP_ERR_INVALID_ARG;
    }

    switch (inbuff->type) {
        case BLE_CONN_UUID_TYPE_16:
            ble_uuid_init_from_buf(&uuid_any, &inbuff->uuid.uuid16, 2);
            ble_uuid = (ble_uuid_t *)&uuid_any.u16;
            break;
        case BLE_CONN_UUID_TYPE_32:
            ble_uuid_init_from_buf(&uuid_any, &inbuff->uuid.uuid32, 4);
            ble_uuid = (ble_uuid_t *)&uuid_any.u32;
            break;
        case BLE_CONN_UUID_TYPE_128:
            ble_uuid_init_from_buf(&uuid_any, inbuff->uuid.uuid128, BLE_UUID128_VAL_LEN);
            ble_uuid = (ble_uuid_t *)&uuid_any.u128;
            break;
        default:
            ESP_LOGE(TAG, "Unsupported UUID type %d in write", inbuff->type);
            esp_ble_conn_link_unref(link);
            return ESP_ERR_INVALID_ARG;
    }

    om = ble_hs_mbuf_from_flat(inbuff->data, inbuff->data_len);
    if (!om) {
        ESP_LOGE(TAG, "Failed to allocate mbuf for write");
        esp_ble_conn_link_unref(link);
        return ESP_ERR_NO_MEM;
    }

    if (!esp_ble_conn_link_op_begin(link)) {
        os_mbuf_free_chain(om);
        esp_ble_conn_link_unref(link);
        return ESP_ERR_TIMEOUT;
    }
    /* Publish this operation's initial result before submission: NimBLE may
     * invoke esp_ble_conn_on_write() synchronously from ble_gattc_write(). */
    link->last_write_rc = ESP_OK;

#if defined(CONFIG_BLE_CONN_MGR_ROLE_CENTRAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
    svc_uuid_t *svc = NULL;
    chr_uuid_t *chr = NULL;

    if (!esp_ble_conn_gatt_lock()) {
        os_mbuf_free_chain(om);
        esp_ble_conn_link_op_end(link);
        esp_ble_conn_link_unref(link);
        return ESP_ERR_TIMEOUT;
    }
    SLIST_FOREACH(svc, &conn_session->uuid_list, next) {
        if (svc->conn_handle != conn_handle) {
            continue;
        }
        chr = esp_ble_conn_chr_find_uuid(conn_session, conn_handle, &svc->gatt_svc.uuid.u, ble_uuid);
        if (chr) {
            chr_val_handle = chr->chr.val_handle;
            break;
        }
    }
    esp_ble_conn_gatt_unlock();

    if (chr_val_handle == 0) {
        ESP_LOGE(TAG, "Incorrect uuid %s in sending", ble_uuid_to_str(ble_uuid, buf));
        if (om) {
            os_mbuf_free_chain(om);
        }
        esp_ble_conn_link_op_end(link);
        esp_ble_conn_link_unref(link);
        return ESP_ERR_INVALID_ARG;
    }
    rc = ble_gattc_write(conn_handle, chr_val_handle, om, esp_ble_conn_on_write, conn_session);
#else
    attr_mbuf_t *attr_mbuf = NULL;
    if (esp_ble_conn_gatt_lock()) {
        attr_mbuf = esp_ble_conn_find_attr_with_uuid(BLE_CONN_HANDLE_INVALID,
                                                     inbuff->type, inbuff->uuid);
        if (attr_mbuf) {
            chr_val_handle = attr_mbuf->attr_handle;
        }
        esp_ble_conn_gatt_unlock();
    }
    if (chr_val_handle == 0) {
        ESP_LOGE(TAG, "Incorrect uuid %s in sending", ble_uuid_to_str(ble_uuid, buf));
        if (om) {
            os_mbuf_free_chain(om);
        }
        esp_ble_conn_link_op_end(link);
        esp_ble_conn_link_unref(link);
        return ESP_ERR_INVALID_ARG;
    }
    rc = ble_gatts_indicate_custom(conn_handle, chr_val_handle, om);
#endif

    if (!rc) {
        ESP_LOGD(TAG, "Sent data, attr_handle = %d", chr_val_handle);
        rc = (xSemaphoreTake(link->semaphore, pdMS_TO_TICKS(CONFIG_BLE_CONN_MGR_WAIT_DURATION * 1000)) != pdPASS) ? ESP_ERR_TIMEOUT : ESP_OK;
        if (rc == ESP_OK && link->last_write_rc != ESP_OK) {
            rc = link->last_write_rc;
        }
    } else {
        ESP_LOGE(TAG, "Error in sending data, rc = %d", rc);
    }

    esp_ble_conn_link_op_end(link);
    esp_ble_conn_link_unref(link);
    return rc;
}

esp_err_t esp_ble_conn_subscribe(esp_ble_conn_desc_t desc, const esp_ble_conn_data_t *inbuff)
{
    if (!inbuff) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_ble_conn_subscribe_by_handle(esp_ble_conn_resolve_data_conn_handle(inbuff), desc, inbuff);
}

esp_err_t esp_ble_conn_subscribe_by_handle(uint16_t conn_handle, esp_ble_conn_desc_t desc, const esp_ble_conn_data_t *inbuff)
{
    esp_err_t rc = ESP_OK;

    ble_uuid_t *ble_uuid = NULL;
    ble_uuid_any_t uuid_any;
    char buf[BLE_UUID_STR_LEN];
    uint16_t handle = 0;
    struct os_mbuf *om = NULL;
    esp_ble_conn_link_t *link = NULL;
    esp_ble_conn_session_t *conn_session = s_conn_session;

    if (!conn_session || !inbuff || conn_handle == BLE_CONN_HANDLE_INVALID || conn_handle > BLE_CONN_HANDLE_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    link = esp_ble_conn_link_find_by_handle(conn_handle);
    if (!link) {
        return ESP_ERR_INVALID_ARG;
    }

    switch (inbuff->type) {
        case BLE_CONN_UUID_TYPE_16:
            ble_uuid_init_from_buf(&uuid_any, &inbuff->uuid.uuid16, 2);
            ble_uuid = (ble_uuid_t *)&uuid_any.u16;
            break;
        case BLE_CONN_UUID_TYPE_32:
            ble_uuid_init_from_buf(&uuid_any, &inbuff->uuid.uuid32, 4);
            ble_uuid = (ble_uuid_t *)&uuid_any.u32;
            break;
        case BLE_CONN_UUID_TYPE_128:
            ble_uuid_init_from_buf(&uuid_any, inbuff->uuid.uuid128, BLE_UUID128_VAL_LEN);
            ble_uuid = (ble_uuid_t *)&uuid_any.u128;
            break;
        default:
            ESP_LOGE(TAG, "Unsupported UUID type %d in subscribe", inbuff->type);
            esp_ble_conn_link_unref(link);
            return ESP_ERR_INVALID_ARG;
    }

    om = ble_hs_mbuf_from_flat(inbuff->data, inbuff->data_len);
    if (!om) {
        ESP_LOGE(TAG, "Failed to allocate mbuf for subscribe");
        esp_ble_conn_link_unref(link);
        return ESP_ERR_NO_MEM;
    }

    if (!esp_ble_conn_link_op_begin(link)) {
        os_mbuf_free_chain(om);
        esp_ble_conn_link_unref(link);
        return ESP_ERR_TIMEOUT;
    }
    /* The write callback can run before ble_gattc_write() returns. */
    link->last_write_rc = ESP_OK;

#if defined(CONFIG_BLE_CONN_MGR_ROLE_CENTRAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
    svc_uuid_t *svc = NULL;
    dsc_uuid_t *dsc = NULL;

    if (!esp_ble_conn_gatt_lock()) {
        os_mbuf_free_chain(om);
        esp_ble_conn_link_op_end(link);
        esp_ble_conn_link_unref(link);
        return ESP_ERR_TIMEOUT;
    }
    SLIST_FOREACH(svc, &conn_session->uuid_list, next) {
        if (svc->conn_handle != conn_handle) {
            continue;
        }
        dsc = esp_ble_conn_dsc_find_uuid(conn_session, conn_handle, &svc->gatt_svc.uuid.u,
                                         ble_uuid, BLE_UUID16_DECLARE(desc));
        if (dsc) {
            handle = dsc->dsc.handle;
            break;
        }
    }
    esp_ble_conn_gatt_unlock();

    if (handle == 0) {
        ESP_LOGE(TAG, "Incorrect uuid %s in descriptors", ble_uuid_to_str(ble_uuid, buf));
        if (om) {
            os_mbuf_free_chain(om);
        }
        esp_ble_conn_link_op_end(link);
        esp_ble_conn_link_unref(link);
        return ESP_ERR_INVALID_ARG;
    }

    rc = ble_gattc_write(conn_handle, handle, om, esp_ble_conn_on_write, conn_session);
#else
    attr_mbuf_t *attr_mbuf = NULL;
    if (esp_ble_conn_gatt_lock()) {
        attr_mbuf = esp_ble_conn_find_attr_with_uuid(BLE_CONN_HANDLE_INVALID,
                                                     inbuff->type, inbuff->uuid);
        if (attr_mbuf) {
            handle = attr_mbuf->attr_handle;
        }
        esp_ble_conn_gatt_unlock();
    }
    if (handle == 0) {
        ESP_LOGE(TAG, "Incorrect uuid %s in descriptors", ble_uuid_to_str(ble_uuid, buf));
        if (om) {
            os_mbuf_free_chain(om);
        }
        esp_ble_conn_link_op_end(link);
        esp_ble_conn_link_unref(link);
        return ESP_ERR_INVALID_ARG;
    }
    rc = ble_gatts_indicate_custom(conn_handle, handle, om);
#endif

    if (!rc) {
        ESP_LOGD(TAG, "Descriptors data, attr_handle = %d", handle);
        rc = (xSemaphoreTake(link->semaphore, pdMS_TO_TICKS(CONFIG_BLE_CONN_MGR_WAIT_DURATION * 1000)) != pdPASS) ? ESP_ERR_TIMEOUT : ESP_OK;
        if (rc == ESP_OK && link->last_write_rc != ESP_OK) {
            rc = link->last_write_rc;
        }
    } else {
        ESP_LOGE(TAG, "Error in descriptors data, rc = %d", rc);
    }

    esp_ble_conn_link_op_end(link);
    esp_ble_conn_link_unref(link);
    return rc;
}

esp_err_t esp_ble_conn_get_chr_handle(uint8_t svc_type, esp_ble_conn_uuid_t svc_uuid,
                                      uint8_t chr_type, esp_ble_conn_uuid_t chr_uuid,
                                      uint8_t inst, uint16_t *out_handle)
{
    size_t svc_count;
    uint8_t seen = 0;
    esp_err_t ret = ESP_ERR_NOT_FOUND;

    if (!s_conn_session || !out_handle || BLE_UUID_TYPE(svc_type) || BLE_UUID_TYPE(chr_type)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!esp_ble_conn_gatt_lock()) {
        return ESP_ERR_TIMEOUT;
    }

    svc_count = esp_ble_conn_svc_list_count();
    for (size_t s = 0; s < svc_count; s++) {
        svc_uuid_t *svc = esp_ble_conn_svc_at_from_oldest(s);

        if (!svc || svc->svc.type != svc_type) {
            continue;
        }
        if (!(BLE_UUID_CMP(svc_type, svc->svc.uuid, svc_uuid))) {
            continue;
        }

        for (int i = 0; i < svc->svc.nu_lookup_count; i++) {
            esp_ble_conn_character_t *chr = &svc->svc.nu_lookup[i];

            if (chr->type != chr_type) {
                continue;
            }
            if (!(BLE_UUID_CMP(chr_type, chr->uuid, chr_uuid))) {
                continue;
            }
            if (seen == inst) {
                uint16_t handle = (svc->chr_handles) ? svc->chr_handles[i] : 0;
                if (handle == 0) {
                    ret = ESP_ERR_INVALID_STATE;
                    goto done;
                }
                *out_handle = handle;
                ret = ESP_OK;
                goto done;
            }
            seen++;
        }
    }

done:
    esp_ble_conn_gatt_unlock();
    return ret;
}

esp_err_t esp_ble_conn_get_peer_chr_handle(uint16_t conn_handle,
                                           uint8_t svc_type, esp_ble_conn_uuid_t svc_uuid,
                                           uint8_t chr_type, esp_ble_conn_uuid_t chr_uuid,
                                           uint16_t *out_handle)
{
    if (!s_conn_session || !out_handle || BLE_UUID_TYPE(svc_type) || BLE_UUID_TYPE(chr_type) ||
            conn_handle == BLE_CONN_HANDLE_INVALID || conn_handle > BLE_CONN_HANDLE_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

#if defined(CONFIG_BLE_CONN_MGR_ROLE_CENTRAL) || defined(CONFIG_BLE_CONN_MGR_ROLE_BOTH)
    ble_uuid_any_t svc_any;
    ble_uuid_any_t chr_any;
    ble_uuid_t *svc_ble = NULL;
    ble_uuid_t *chr_ble = NULL;
    chr_uuid_t *chr = NULL;
    esp_ble_conn_link_t *link = esp_ble_conn_link_find_by_handle(conn_handle);

    if (!link) {
        return ESP_ERR_NOT_FOUND;
    }

    switch (svc_type) {
        case BLE_CONN_UUID_TYPE_16:
            ble_uuid_init_from_buf(&svc_any, &svc_uuid.uuid16, 2);
            svc_ble = (ble_uuid_t *)&svc_any.u16;
            break;
        case BLE_CONN_UUID_TYPE_32:
            ble_uuid_init_from_buf(&svc_any, &svc_uuid.uuid32, 4);
            svc_ble = (ble_uuid_t *)&svc_any.u32;
            break;
        case BLE_CONN_UUID_TYPE_128:
            ble_uuid_init_from_buf(&svc_any, svc_uuid.uuid128, BLE_UUID128_VAL_LEN);
            svc_ble = (ble_uuid_t *)&svc_any.u128;
            break;
        default:
            esp_ble_conn_link_unref(link);
            return ESP_ERR_INVALID_ARG;
    }

    switch (chr_type) {
        case BLE_CONN_UUID_TYPE_16:
            ble_uuid_init_from_buf(&chr_any, &chr_uuid.uuid16, 2);
            chr_ble = (ble_uuid_t *)&chr_any.u16;
            break;
        case BLE_CONN_UUID_TYPE_32:
            ble_uuid_init_from_buf(&chr_any, &chr_uuid.uuid32, 4);
            chr_ble = (ble_uuid_t *)&chr_any.u32;
            break;
        case BLE_CONN_UUID_TYPE_128:
            ble_uuid_init_from_buf(&chr_any, chr_uuid.uuid128, BLE_UUID128_VAL_LEN);
            chr_ble = (ble_uuid_t *)&chr_any.u128;
            break;
        default:
            esp_ble_conn_link_unref(link);
            return ESP_ERR_INVALID_ARG;
    }

    if (!esp_ble_conn_gatt_lock()) {
        esp_ble_conn_link_unref(link);
        return ESP_ERR_TIMEOUT;
    }
    chr = esp_ble_conn_chr_find_uuid(s_conn_session, conn_handle, svc_ble, chr_ble);
    if (!chr) {
        esp_ble_conn_gatt_unlock();
        esp_ble_conn_link_unref(link);
        return ESP_ERR_NOT_FOUND;
    }
    *out_handle = chr->chr.val_handle;
    esp_ble_conn_gatt_unlock();
    esp_ble_conn_link_unref(link);
    return ESP_OK;
#else
    (void)svc_uuid;
    (void)chr_uuid;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t esp_ble_conn_add_svc(const esp_ble_conn_svc_t *svc)
{
    svc_uuid_t *svc_uuid = NULL;
    esp_ble_conn_session_t *conn_session = s_conn_session;

    if (!conn_session || !svc || BLE_UUID_TYPE(svc->type)) {
        return ESP_ERR_INVALID_ARG;
    }

    for (uint8_t i = 0; i < svc->nu_lookup_count; i ++) {
        if (BLE_UUID_TYPE(svc->nu_lookup[i].type)) {
            return ESP_ERR_INVALID_ARG;
        }
    }

    svc_uuid = calloc(1, sizeof(svc_uuid_t));
    if (!svc_uuid) {
        return ESP_ERR_NO_MEM;
    }
    svc_uuid->conn_handle = BLE_CONN_HANDLE_INVALID;

    svc_uuid->svc.nu_lookup = calloc(svc->nu_lookup_count, sizeof(esp_ble_conn_character_t));
    if (!svc_uuid->svc.nu_lookup) {
        free(svc_uuid);
        return ESP_ERR_NO_MEM;
    }

    if (svc->nu_lookup_count > 0) {
        svc_uuid->chr_handles = calloc(svc->nu_lookup_count, sizeof(uint16_t));
        if (!svc_uuid->chr_handles) {
            free(svc_uuid->svc.nu_lookup);
            free(svc_uuid);
            return ESP_ERR_NO_MEM;
        }
    }

    svc_uuid->svc.type = svc->type;
    svc_uuid->svc.nu_lookup_count = svc->nu_lookup_count;
    memcpy(&svc_uuid->svc.uuid, &svc->uuid, sizeof(svc->uuid));
    for (uint8_t i = 0; i < svc->nu_lookup_count; i ++) {
        svc_uuid->svc.nu_lookup[i].name = strdup(svc->nu_lookup[i].name);
        svc_uuid->svc.nu_lookup[i].type = svc->nu_lookup[i].type;
        memcpy(&svc_uuid->svc.nu_lookup[i].uuid, &svc->nu_lookup[i].uuid, sizeof(svc->nu_lookup[i].uuid));
        svc_uuid->svc.nu_lookup[i].flag = svc->nu_lookup[i].flag;
        svc_uuid->svc.nu_lookup[i].uuid_fn = svc->nu_lookup[i].uuid_fn;
    }
    SLIST_INSERT_HEAD(&conn_session->uuid_list, svc_uuid, next);

    return ESP_OK;
}

esp_err_t esp_ble_conn_remove_svc(const esp_ble_conn_svc_t *svc)
{
    svc_uuid_t *svc_uuid = NULL;
    esp_ble_conn_session_t *conn_session = s_conn_session;

    if (!conn_session || !svc || BLE_UUID_TYPE(svc->type)) {
        return ESP_ERR_INVALID_ARG;
    }

    for (uint8_t i = 0; i < svc->nu_lookup_count; i ++) {
        if (BLE_UUID_TYPE(svc->nu_lookup[i].type)) {
            return ESP_ERR_INVALID_ARG;
        }
    }

    svc_uuid_t *svc_uuid_tmp = NULL;
    SLIST_FOREACH_SAFE(svc_uuid, &conn_session->uuid_list, next, svc_uuid_tmp) {
        if (svc_uuid->conn_handle == BLE_CONN_HANDLE_INVALID &&
                (BLE_UUID_CMP(svc->type, svc_uuid->svc.uuid, svc->uuid))) {
            SLIST_REMOVE(&conn_session->uuid_list, svc_uuid, svc_uuid_t, next);
            free(svc_uuid->chr_handles);
            svc_uuid->chr_handles = NULL;
            esp_ble_conn_del_svc(&svc_uuid->svc);
            free(svc_uuid);
            break;
        }
    }

    return ESP_OK;
}
