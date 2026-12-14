/*
 * Cloud_Broadcast_Screen - 4G 联网
 *
 * 流程照 SDK 的 demo_zhongyi_ai/ai_net.c：
 *   等注网 -> 设置 APN -> 同步方式拨号 -> 轮询 PDP 状态直到拿到 IP。
 *
 * 模块默认 APN 未必适配手里的卡（常见是厂家测试 APN），所以这里
 * 依次尝试：模块默认 -> cmnet(移动) -> 3gnet(联通) -> ctnet(电信)，
 * 哪个先激活就用哪个。断网后自动重拨，整个流程跑在独立任务里。
 */

#include <stdio.h>
#include <string.h>

#include "liot_datacall.h"
#include "liot_log.h"
#include "liot_os.h"

#include "net.h"

#define NET_SIM             0
#define NET_CID             1
#define NET_TASK_STACK      10240
#define NET_REG_TIMEOUT_S   60
#define NET_POLL_MS         500
#define NET_ACTIVE_WAIT_MS  30000
#define NET_KEEPALIVE_S     30

static const char *const s_apn_list[] = {
    "",         /* 模块默认 / 自动 APN */
    "cmnet",    /* 中国移动 */
    "3gnet",    /* 中国联通 */
    "ctnet",    /* 中国电信 */
};

static liot_task_t s_task;
static int         s_ready;
static char        s_ip[20] = "";
static char        s_apn[16] = "";
static char        s_status[24] = "init";

/* 查一下模块当前的默认 APN，方便日志里核对用的是哪家 */
static void net_log_default_apn(void)
{
    Liot_DataCallCFG_t cfg;

    memset(&cfg, 0, sizeof(cfg));
    cfg.method = LIOT_DATACALL_APN_GET;

    if (Liot_DataCallCfgDefaultEpsBearer(&cfg) == LIOT_DATACALL_SUCCESS) {
        liot_trace("[M4] default apn: %s\r\n", cfg.apn);
    } else {
        liot_trace("[M4] query default apn failed\r\n");
    }
}

/* 这块板（F6D_A）用 liot_get_data_call_info 查 CID1 时，状态会一直停在
 * ACTIVING，哪怕已经拿到可用 IP。可靠判断是：
 *   profile 已激活 + 默认 PDN 里有非 0 的 IPv4 地址。 */
static int net_check_active(void)
{
    liot_data_call_default_pdn_info_s pdn;
    liot_data_call_info_t info;

    if (!liot_datacall_get_sim_profile_is_active(NET_SIM, NET_CID)) {
        return 0;
    }

    memset(&pdn, 0, sizeof(pdn));
    if (liot_datacall_get_default_pdn_info(NET_SIM, &pdn) == LIOT_DATACALL_SUCCESS &&
        (pdn.ip_version == LIOT_DATA_TYPE_IP || pdn.ip_version == LIOT_DATA_TYPE_IPV4V6) &&
        pdn.ipv4.addr != 0) {
        strncpy(s_ip, liot_ip4addr_ntoa(&pdn.ipv4), sizeof(s_ip) - 1);
        s_ip[sizeof(s_ip) - 1] = '\0';
        return 1;
    }

    memset(&info, 0, sizeof(info));
    if (liot_get_data_call_info(NET_SIM, NET_CID, &info) == LIOT_DATACALL_SUCCESS &&
        (info.ip_version == LIOT_DATA_TYPE_IP || info.ip_version == LIOT_DATA_TYPE_IPV4V6) &&
        info.v4.addr.ip.addr != 0) {
        strncpy(s_ip, liot_ip4addr_ntoa(&info.v4.addr.ip), sizeof(s_ip) - 1);
        s_ip[sizeof(s_ip) - 1] = '\0';
        return 1;
    }

    return 0;
}

static int net_wait_active(void)
{
    int waited = 0;

    while (waited < NET_ACTIVE_WAIT_MS) {
        if (net_check_active()) {
            return 0;
        }

        /* 每 5 秒打一次现场，方便判断卡在哪一步 */
        if ((waited % 5000) == 0) {
            liot_data_call_default_pdn_info_s pdn;
            liot_data_call_info_t info;
            liot_datacall_errcode_e pdn_ret;

            memset(&pdn, 0, sizeof(pdn));
            memset(&info, 0, sizeof(info));
            pdn_ret = liot_datacall_get_default_pdn_info(NET_SIM, &pdn);
            (void)liot_get_data_call_info(NET_SIM, NET_CID, &info);

            liot_trace("[M4] wait active=%d pdn_ret=0x%x type=%d ip=0x%x state=%d\r\n",
                       liot_datacall_get_sim_profile_is_active(NET_SIM, NET_CID) ? 1 : 0,
                       (unsigned int)pdn_ret, (int)pdn.ip_version,
                       (unsigned int)pdn.ipv4.addr, (int)info.v4.state);
        }

        liot_rtos_task_sleep_ms(NET_POLL_MS);
        waited += NET_POLL_MS;
    }
    return -1;
}

/* 用指定 APN 拨一次号，成功激活返回 0。空串表示沿用模块默认 APN。 */
static int net_dial_with(const char *apn)
{
    liot_datacall_errcode_e ret;

    liot_set_data_call_asyn_mode(NET_SIM, NET_CID, 0);

    /* 非默认 APN：先写进 CID1 的 PDP 配置，再拨号，否则模块仍用旧配置 */
    if (apn[0] != '\0') {
        Liot_DataCallCFG_t cfg;

        memset(&cfg, 0, sizeof(cfg));
        strncpy(cfg.apn, apn, sizeof(cfg.apn) - 1);
        cfg.apn_len = (uint16_t)strlen(cfg.apn);
        cfg.ip_version = LIOT_PS_PDN_TYPE_IP_V4;
        cfg.method = LIOT_DATACALL_APN_SET;

        if (Liot_DataCallCfgDefaultEpsBearer(&cfg) != LIOT_DATACALL_SUCCESS) {
            liot_trace("[M4] apn '%s' set failed\r\n", apn);
            return -1;
        }
    }

    ret = liot_start_data_call(NET_SIM, NET_CID, 1, (CHAR *)apn,
                               (CHAR *)"", (CHAR *)"", 0);
    if (ret != LIOT_DATACALL_SUCCESS && ret != LIOT_DATACALL_REPEAT_ACTIVE_ERR) {
        liot_trace("[M4] apn '%s' start failed, ret=0x%x\r\n",
                   apn, (unsigned int)ret);
        return -1;
    }

    if (net_wait_active() != 0) {
        liot_trace("[M4] apn '%s' active timeout\r\n", apn);
        (void)liot_stop_data_call(NET_SIM, NET_CID);
        liot_rtos_task_sleep_s(2);
        return -1;
    }

    return 0;
}

static void net_task(void *argv)
{
    liot_datacall_errcode_e ret;
    unsigned int i;
    int linked;

    (void)argv;

    while (1) {
        if (s_ready) {
            /* 已联网：定时检查 PDP 还在不在 */
            liot_rtos_task_sleep_s(NET_KEEPALIVE_S);
            if (net_check_active()) {
                continue;
            }
            s_ready = 0;
            s_ip[0] = '\0';
            strcpy(s_status, "lost");
            liot_trace("[M4] data call lost, redial\r\n");
        }

        /* 1. 等注网 */
        ret = liot_network_register_wait(NET_SIM, NET_REG_TIMEOUT_S);
        if (ret != LIOT_DATACALL_SUCCESS) {
            snprintf(s_status, sizeof(s_status), "reg:%d", (int)ret);
            liot_trace("[M4] register failed, ret=%d\r\n", (int)ret);
            liot_rtos_task_sleep_s(5);
            continue;
        }
        liot_trace("[M4] network registered\r\n");

        if (s_apn[0] == '\0') {
            net_log_default_apn();
        }

        /* 2. 依次试 APN，直到激活 */
        linked = 0;

        for (i = 0; i < sizeof(s_apn_list) / sizeof(s_apn_list[0]); i++) {
            if (net_dial_with(s_apn_list[i]) == 0) {
                strncpy(s_apn, s_apn_list[i][0] ? s_apn_list[i] : "default",
                        sizeof(s_apn) - 1);
                s_apn[sizeof(s_apn) - 1] = '\0';
                linked = 1;
                break;
            }
        }

        if (!linked) {
            strcpy(s_status, "apn");
            liot_trace("[M4] no apn worked, retry later\r\n");
            liot_rtos_task_sleep_s(15);
            continue;
        }

        s_ready = 1;
        strcpy(s_status, "ok");
        liot_trace("[M4] network ready, ip=%s apn=%s\r\n", s_ip, s_apn);
    }
}

int net_init(void)
{
    if (liot_rtos_task_create(&s_task, NET_TASK_STACK, LIOT_APP_TASK_PRIORITY,
                              "net_task", net_task, NULL) != LIOT_OSI_SUCCESS) {
        strcpy(s_status, "task");
        return -1;
    }
    return 0;
}

int net_is_ready(void)
{
    return s_ready;
}

const char *net_status_str(void)
{
    return s_status;
}

const char *net_ip_str(void)
{
    return s_ip;
}
