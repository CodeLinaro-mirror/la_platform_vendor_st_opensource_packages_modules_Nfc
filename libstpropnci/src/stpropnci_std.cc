/******************************************************************************
 *
 *  Copyright (C) 2025 STMicroelectronics
 *
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at:
 *
 *  http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 *
 ******************************************************************************/
#include <pthread.h>
#include <unistd.h>
#include <string.h>
#include <stpropnci-internal.h>
#include <nfc_api.h>

static void stpropnci_process_core_reset_ntf(const uint8_t *payload,
                                             const uint16_t payloadlen);
static bool stpropnci_send_core_set_config_for_disc(bool la_sel_info,
                                                    bool lptd);
static bool stpropnci_cb_proc_set_config_for_disc_rsp(bool dir_from_upper,
                                                      const uint8_t *payload,
                                                      const uint16_t payloadlen,
                                                      uint8_t mt, uint8_t gid,
                                                      uint8_t oid);
static bool stpropnci_prop_std_exitframe_is_supported();
static bool stpropnci_prop_std_exitframe_clear_step1();
static bool stpropnci_prop_std_exitframe_clear_step2(bool dir_from_upper,
                                                     const uint8_t *payload,
                                                     const uint16_t payloadlen,
                                                     uint8_t mt, uint8_t gid,
                                                     uint8_t oid);
static bool stpropnci_prop_std_exitframe_clear_sendeediscover();
static bool stpropnci_cb_core_reset_rsp(
    __attribute__((unused)) bool dir_from_upper, const uint8_t *payload,
    const uint16_t payloadlen, __attribute__((unused)) uint8_t mt,
    __attribute__((unused)) uint8_t gid, __attribute__((unused)) uint8_t oid);
static void stpropnci_prop_std_insert_blocked_routes(bool iso, bool mifare,
                                                     uint16_t idx,
                                                     uint16_t len);
static bool stpropnci_prop_std_add_new_rt_cmd_cb(bool dir_from_upper,
                                                 const uint8_t *payload,
                                                 const uint16_t payloadlen,
                                                 uint8_t mt, uint8_t gid,
                                                 uint8_t oid);

/*******************************************************************************
**
** Function         stpropnci_process_std
**
** Description      Called upon incoming messages with standard GID (CORE/RF/EE)
**
** Returns          true if message was handled and processing should stop.
**
*******************************************************************************/
bool stpropnci_process_std(bool inform_only, bool dir_from_upper,
                           const uint8_t *payload, const uint16_t payloadlen,
                           uint8_t mt, uint8_t gid, uint8_t oid) {
  bool handled = false;
  uint8_t *buf = stpropnci_state.tmpbuff;
  uint16_t *buflen = stpropnci_state.tmpbufflen;
  uint8_t *pp = buf, *paylen;

  stpropnci_tmpbuff_reset();

  if (inform_only) {
    // Process the updates as needed
    if ((mt == NCI_MT_NTF) && (gid == NCI_GID_CORE) &&
        (oid == NCI_MSG_CORE_RESET)) {
      stpropnci_process_core_reset_ntf(payload, payloadlen);
    }

    return false;
  }

  if (mt == NCI_MT_DATA) {
    // the gid is actually the connection id in this case
    switch (gid) {
      case NFC_RF_CONN_ID:
        if (dir_from_upper == MSG_DIR_FROM_STACK) {
          // save the timestamp
          (void)clock_gettime(CLOCK_MONOTONIC, &stpropnci_state.ts_last_rf_tx);
          if (stpropnci_state.is_reader_activation && (payloadlen == 3)) {
            stpropnci_state.is_tx_empty_iframe = true;
          }
        } else {
          // clear timestamp
          memset(&stpropnci_state.ts_last_rf_tx, 0,
                 sizeof(stpropnci_state.ts_last_rf_tx));

          if (stpropnci_state.is_reader_activation && (payloadlen == 3)) {
            if (stpropnci_state.is_tx_empty_iframe) {
              stpropnci_state.is_tx_empty_iframe = false;
            } else {
              // trash frame
              LOG_D("Discard received empty I Frame (not pres check)");
              handled = true;
            }
          }
        }
        break;

      case NFC_HCI_CONN_ID:
        if (dir_from_upper == MSG_DIR_FROM_NFCC) {
          if (payloadlen == 3) {
            LOG_D("Discard received empty HCI frame");
            handled = true;
          }
        }
        break;

      case NFC_T4TNFCEE_CONN_ID:
        break;
    }

    return handled;
  }

  // Other cases, CMD/RSP/NTF
  switch (gid) {
    case NCI_GID_CORE:
      switch (oid) {
        case NCI_MSG_CORE_RESET:
          if (mt == NCI_MT_NTF) {
            stpropnci_process_core_reset_ntf(payload, payloadlen);
          }
          break;

        case NCI_MSG_CORE_INIT:
          if (mt == NCI_MT_RSP) {
            if (payloadlen < 11 || payload[3] != NCI_STATUS_OK) break;
            uint16_t new_len, rt_max_length = (payload[10] << 8) + payload[9];
            // Shorten RT size by 10 to include blocked ISO-DEP route to
            // DH/MIFARE blocked route
            new_len = rt_max_length - 10;
            stpropnci_state.rt_max_size = rt_max_length;
            LOG_D("CORE_INIT_RSP: RT max length %d->%d", rt_max_length,
                  new_len);
            memcpy(pp, payload, payloadlen);
            pp[9] = (uint8_t)(new_len & 0x00FF);
            pp[10] = (uint8_t)((new_len & 0xFF00) >> 8);
            *buflen = payloadlen;
            handled =
                stpropnci_pump_post(MSG_DIR_TO_STACK, stpropnci_state.tmpbuff,
                                    *stpropnci_state.tmpbufflen, nullptr);
          }
          break;

        case NCI_MSG_CORE_GEN_ERR_STATUS:
          if (mt == NCI_MT_NTF) {
            if (payloadlen <= 3) {
              LOG_E("CORE_GENERIC_ERROR_NTF length too short: %d", payloadlen);
              break;
            }

            // check the error status
            switch (payload[3]) {
              case NCI_STATUS_ACTIVATION_FAILED:
                // Stop the field watchdog
                stpropnci_pump_watchdog_remove(WD_FIELD_ON_TOO_LONG);
                break;

              case ST_NCI_STATUS_PROP_BUFFER_OVERFLOW:
                LOG_E(
                    "NFCC has overflown (IRQ not fast enough?), trigger "
                    "recovery to ensure resync state");
                handled = stpropnci_send_core_reset_ntf_recovery(
                    ST_NCI_STATUS_PROP_BUFFER_OVERFLOW);
                break;

              case ST_NCI_STATUS_PROP_PLL_LOCK_ISSUE:
                if (HW_VERSION == HW_VERSION_ST21NFCD) {
                  LOG_E(
                      "PLL lock error (platform clock issue?), ST21NFCD cannot "
                      "recover it, trigger recovery");
                  handled = stpropnci_send_core_reset_ntf_recovery(
                      ST_NCI_STATUS_PROP_PLL_LOCK_ISSUE);
                }
                break;
            }
          }
          break;

        case NCI_MSG_CORE_SET_POWER_SUB_STATE:
          if (mt == NCI_MT_CMD) {
            if (payloadlen <= 3) {
              LOG_E("CORE_SET_POWER_SUB_STATE length too short: %d",
                    payloadlen);
              break;
            }
            // Going to screen off ?
            if (payload[3] == 0x01 || payload[3] == 0x03) {
              if (stpropnci_state
                      .use_field_on_too_long_after_screen_off_timer &&
                  stpropnci_state.pwr_mon_isActiveRW) {
                // Start the watchdog for CLF power monitoring
                // if STNFC_ACTIVERW_TIMER is set in HAL
                if (!stpropnci_pump_watchdog_add(WD_ACTIVE_RW_TOO_LONG, 5000)) {
                  LOG_E("Failed to add watchdog on PWR_MON_OFF, continue");
                }
              }
            }
          }
          break;

        case NCI_MSG_CORE_CONN_CREDITS:
          if ((payload[4] == NFC_HCI_CONN_ID) &&
              (stpropnci_state.hci_cr_cnt > 0)) {
            stpropnci_state.hci_cr_cnt--;
            // Do not send to stack
            handled = true;
          }
          break;

        case NCI_MSG_CORE_SET_CONFIG:
          if (mt == NCI_MT_CMD) {
            if (payloadlen <= 5) {
              LOG_E("NCI_MSG_CORE_SET_CONFIG length too short: %d", payloadlen);
              break;
            }
            for (int i = 4; i < payloadlen;) {
              if (payload[i] == NFC_PMID_LA_SEL_INFO) {
                stpropnci_state.la_sel_info =
                    stpropnci_state.la_sel_info_from_stack = payload[i + 2];
                stpropnci_state.la_sel_info_set_by_stack = true;
                LOG_D("NCI_MSG_CORE_SET_CONFIG LA_SEL_INFO=0x%02x",
                      stpropnci_state.la_sel_info);
                break;
              } else if (payload[i] == ST_NCI_PARAM_ID_DIS_LPTD) {
                stpropnci_state.lptd_value = payload[i + 2];
                LOG_D("NCI_MSG_CORE_SET_CONFIG(DIS_LPTD=0x%02x)",
                      stpropnci_state.lptd_value);
              }
              i += 2 + payload[i + 1];
            }
          }
          break;

        default:
          // We are not interested in others
          break;
      }

      break;

    case NCI_GID_RF_MANAGE:
      switch (oid) {
        case NCI_MSG_RF_SET_ROUTING:
          if (mt == NCI_MT_CMD) {
            if (payloadlen < 5) break;
            uint8_t nb_entries = 0;
            uint8_t route_a = 0x00, route_b = 0x00, route_f = 0x00,
                    route_f_ps = 0x00, route_sc = 0x00, route_sc_ps = 0x00;
            uint16_t idx = 5, idx_a = 0, idx_b = 0, idx_block, idx_f = 0,
                     idx_sc = 0, idx_tech = 0;
            bool need_block_mifare = false;
            bool need_add_rt_cmd = false;
            int16_t more;
            memcpy(pp, payload, payloadlen);

            more = payload[3];
            LOG_D("RF_SET_ROUTING_CMD: more=%d, payloadlen=%d", more,
                  (payloadlen - 3));

            // on a new route, reset the free size information.
            if (!stpropnci_state.rt_is_updating) {
              stpropnci_state.rt_free_size = stpropnci_state.rt_max_size;
            }
            // is this the last segment ?
            if (more == 0x01) {
              stpropnci_state.rt_is_updating = true;
            } else {
              stpropnci_state.rt_is_updating = false;
            }

            // Check routing for listen tech
            while (nb_entries < payload[4]) {
              // Check AID route - Add blocking if needed
              if ((payload[idx] & 0xF) == NFC_ROUTE_TAG_AID) {
                // Check if any AID other than default was blocked
                if (stpropnci_state.is_allow_aid_fallback &&
                    (payload[idx] & NCI_ROUTE_QUAL_BLOCK_ROUTE) != 0 &&
                    (payload[idx + 1] > 2)) {
                  // Don't block other power modes for non-empty AIDs
                  pp[idx] &= ~NCI_ROUTE_QUAL_BLOCK_ROUTE;
                }
              } else if (((payload[idx] & 0xF) == NFC_ROUTE_TAG_SYSCODE) &&
                         (idx_sc == 0)) {  // first sc route = default
                idx_sc = idx;
                route_sc = payload[idx + 2];
                route_sc_ps = payload[idx + 3];
              } else if (((payload[idx] & 0xF) == NFC_ROUTE_TAG_PROTO) &&
                         (payload[idx + 4] == NFC_PROTOCOL_ISO_DEP)) {
                // Check if ISO-DEP route to DH blocked needed
                if (payload[idx + 2] != 0x00) {
                  // Need to insert blocked ISO-DEP route to DH
                  stpropnci_state.need_iso_dh = true;
                  LOG_D("Need to block ISO-DEP for route DH");
                }
              } else if ((payload[idx] & 0xF) == NFC_ROUTE_TAG_TECH) {
                if (idx_tech == 0) {
                  // Index of the first tech entry found in the table
                  idx_tech = idx;
                }
                if (payload[idx + 4] == NCI_RF_TECHNOLOGY_A) {
                  idx_a = idx;
                  route_a = payload[idx + 2];
                  stpropnci_state.listen_tech_a_route = route_a;
                  // Check if MIFARE protocol needs to be blocked:
                  // If listen tech A is routed on DH
                  // And at least one NFCEE supports MIFARE
                  if (stpropnci_state.listen_tech_a_route == 0x00) {
                    for (int i = 0; i < stpropnci_state.nb_ee_info; i++) {
                      // Find route and check supported listen tech A
                      // protocols If Mifare supported
                      if ((stpropnci_state.ee_info[i].la &
                           NFC_PROTO_T2T_MASK) == NFC_PROTO_T2T_MASK) {
                        stpropnci_state.block_mifare_route =
                            stpropnci_state.ee_info[i].nfcee_id;
                        need_block_mifare = true;
                        LOG_D(
                            "Need to block MIFARE for route "
                            "0x%02x",
                            stpropnci_state.block_mifare_route);
                        break;
                      }
                    }
                  }
                } else if (payload[idx + 4] == NCI_RF_TECHNOLOGY_B) {
                  idx_b = idx;
                  route_b = payload[idx + 2];
                } else if (payload[idx + 4] == NCI_RF_TECHNOLOGY_F) {
                  idx_f = idx;
                  route_f = payload[idx + 2];
                  route_f_ps = payload[idx + 3];
                }
              }
              idx += (payload[idx + 1] + 2);
              nb_entries++;
            }
            if (stpropnci_state.is_card_a_on) {
              LOG_D("Routing techA/B to NDEF-NFCEE");
              // Route Tech to NDEF-NFCEE
              // All power states
              if (idx_a) {
                pp[idx_a + 2] = 0x10;
                pp[idx_a + 3] = 0x3B;
              }
              if (idx_b) {
                pp[idx_b + 2] = 0x10;
                pp[idx_b + 3] = 0x3B;
              }
            } else {
              if ((route_a != route_b) && (idx_a != 0) && (idx_b != 0)) {
                LOG_D(
                    "route_a=0x%x, route_b=0x%x, not same route, block tech "
                    "routed to DH",
                    route_a, route_b);
                // If route is 0, means this tech was not supported by original
                // route. This is the one we want to block.
                if (route_a == 0x00) {
                  idx_block = idx_a;
                  if (need_block_mifare) {
                    need_block_mifare = false;
                    LOG_D("Cancel MIFARE blocking");
                  }
                } else {
                  idx_block = idx_b;
                }
                pp[idx_block] |= 0x40;
                // No power states allowed
                pp[idx_block + 3] = 0x00;
              }

              if (idx_sc != 0) {
                // we have the default SC in this command
                if ((route_sc & 0x80) == 0x80) {
                  // default SC route to an HCI EE
                  // The power state is 01 in case of secure_nfc,
                  // the value from DEFAULT_SYS_CODE_PWR_STATE otherwise.
                  if ((route_sc_ps == 0x00) &&
                      (stpropnci_state.is_ese_felica_enabled)) {
                    // Change the system code power state to 0x3B
                    LOG_D(
                        "Overwrite power state for default system code route");
                    pp[idx_sc + 3] = 0x3B;
                  }
                }
              }
            }

            *buflen = payloadlen;

            if ((more == false) && (idx_a == 0)) {
              LOG_E("Inconsistent state, no TECH_A entry ?");
              stpropnci_state.need_iso_dh = false;
            }

            if ((idx_tech != 0) &&
                (stpropnci_state.need_iso_dh || need_block_mifare)) {
              // Check if insertation of ISO-DEP block entry will not cause
              // overflow in current table
              if (payloadlen + (stpropnci_state.need_iso_dh ? 5 : 0) +
                      (need_block_mifare ? 5 : 0) >
                  MAX_NCI_MESSAGE_LEN) {
                LOG_D(
                    "Need to send current route cmd with more=1 to insert "
                    "blocked route in next cmd");
                if (payloadlen - idx_tech >
                    sizeof(stpropnci_state.data_next_table)) {
                  LOG_E(
                      "Sanity check failed, not enough space to save next "
                      "table data");
                  stpropnci_state.need_iso_dh = false;
                  need_block_mifare = false;
                } else {
                  stpropnci_state.need_iso_dh_next =
                      stpropnci_state.need_iso_dh;
                  stpropnci_state.need_block_mifare_next = need_block_mifare;
                  // all TLVs after PROTO entries are always 5 bytes long.
                  // save the last TLV that
                  memcpy(stpropnci_state.data_next_table, &payload[idx_tech],
                         payloadlen - idx_tech);
                  stpropnci_state.data_next_table_len = payloadlen - idx_tech;
                  // Update payload length and nb TVLs to mirror removal of
                  // last TLV
                  pp[2] -= (payloadlen - idx_tech);
                  pp[4] -= (payloadlen - idx_tech) / 5;

                  *buflen -= (payloadlen - idx_tech);

                  if (more == false) {
                    need_add_rt_cmd = true;
                    // Update flag in the command
                    pp[3] = 0x01;
                  } else {
                    LOG_E("Inconsistent state, other PROTO entry ?");
                  }
                }
              } else {
                // do it now in this table as we have space, and clear the flag
                // to avoid doing it again in next table
                stpropnci_prop_std_insert_blocked_routes(
                    stpropnci_state.need_iso_dh, need_block_mifare, idx_tech,
                    payloadlen);
                stpropnci_state.need_iso_dh = false;
                need_block_mifare = false;
              }
            }

            // send it
            if (need_add_rt_cmd) {
              need_add_rt_cmd = false;
              handled =
                  stpropnci_pump_post(MSG_DIR_TO_NFCC, stpropnci_state.tmpbuff,
                                      *stpropnci_state.tmpbufflen,
                                      stpropnci_prop_std_add_new_rt_cmd_cb);
            } else {
              handled =
                  stpropnci_pump_post(MSG_DIR_TO_NFCC, stpropnci_state.tmpbuff,
                                      *stpropnci_state.tmpbufflen, nullptr);
            }

            // Update available size in routing table
            // Remove 5 bytes (header + more + nb config bytes)
            stpropnci_state.rt_free_size -= (*buflen - 5);
            LOG_D("Sent %d bytes, available size in RT=%d", (*buflen - 5),
                  stpropnci_state.rt_free_size);
          }
          break;

        case NCI_MSG_RF_GET_ROUTING:
          if (mt == NCI_MT_NTF) {
            // Transform into ST_PROP_NCI_GET_LISTEN_ROUTING_TABLE
            NCI_MSG_BLD_HDR0(pp, NCI_MT_NTF, NCI_GID_PROP);
            NCI_MSG_BLD_HDR1(pp, ST_PROP_NCI_OID);
            paylen = pp++;

            // If more
            if ((payload[3] & 0x0F) == 0x00) {
              UINT8_TO_STREAM(pp, ST_PROP_NCI_GET_LISTEN_ROUTING_TABLE);
            } else {
              UINT8_TO_STREAM(pp, ST_PROP_NCI_GET_LISTEN_ROUTING_TABLE_MORE);
            }

            ARRAY_TO_STREAM(pp, &payload[4], payload[2] - 1);  // routing table

            *paylen = pp - (paylen + 1);
            *buflen = pp - buf;
            // send it
            handled =
                stpropnci_pump_post(MSG_DIR_TO_STACK, stpropnci_state.tmpbuff,
                                    *stpropnci_state.tmpbufflen, nullptr);
          }
          break;

        case NCI_MSG_RF_DISCOVER:
          if (mt == NCI_MT_CMD) {
            // Check if wait needed
            if (stpropnci_state.ts_last_rf_deactivate.tv_sec != 0) {
              struct timespec now;
              (void)clock_gettime(CLOCK_MONOTONIC, &now);

              // add 40ms to last DEACTIVATE
              stpropnci_state.ts_last_rf_deactivate.tv_nsec += 40000000LL;
              // check for overflow
              if (stpropnci_state.ts_last_rf_deactivate.tv_nsec >=
                  1000000000LL) {
                stpropnci_state.ts_last_rf_deactivate.tv_sec += 1;
                stpropnci_state.ts_last_rf_deactivate.tv_nsec -= 1000000000LL;
              }

              if ((now.tv_sec < stpropnci_state.ts_last_rf_deactivate.tv_sec) ||
                  ((now.tv_sec ==
                    stpropnci_state.ts_last_rf_deactivate.tv_sec) &&
                   (now.tv_nsec <
                    stpropnci_state.ts_last_rf_deactivate.tv_nsec))) {
                struct timespec req;
                req.tv_sec =
                    stpropnci_state.ts_last_rf_deactivate.tv_sec - now.tv_sec;
                if (stpropnci_state.ts_last_rf_deactivate.tv_nsec >=
                    now.tv_nsec) {
                  req.tv_nsec = stpropnci_state.ts_last_rf_deactivate.tv_nsec -
                                now.tv_nsec;
                } else {
                  req.tv_sec--;
                  req.tv_nsec = 1000000000LL +
                                stpropnci_state.ts_last_rf_deactivate.tv_nsec -
                                now.tv_nsec;
                }
                LOG_D("Wait %ld.%09ld before sending RF_DISCOVER_CMD",
                      req.tv_sec, req.tv_nsec);
                (void)nanosleep(&req, nullptr);
              }
              // clear timestamp
              memset(&stpropnci_state.ts_last_rf_deactivate, 0,
                     sizeof(stpropnci_state.ts_last_rf_deactivate));
            }

            (void)clock_gettime(CLOCK_MONOTONIC,
                                &stpropnci_state.ts_last_rf_discovery);

            if (payloadlen < 4 || payloadlen > sizeof(stpropnci_state.rf_disc_cmd)) break;
            // Save a copy of RF_DISCOVER_CMD to send later
            stpropnci_state.rf_disc_cmd_length = payloadlen;
            memcpy(stpropnci_state.rf_disc_cmd, payload, payloadlen);
            stpropnci_state.is_rfst_not_idle = true;

            // Check content of RF_DISCOVER_CMD
            uint8_t poll_cnt = 0, listen_cnt = 0;
            for (int i = 4; i < payloadlen; i += 2) {
              if (payload[i] < NCI_DISCOVERY_TYPE_LISTEN_A) {
                // Reader mode activation
                poll_cnt++;
              } else {
                listen_cnt++;
              }
            }

            bool lptd_needed = false;
            // If no listen mode and LPTD=0x00, set lptd_removed flag
            if ((listen_cnt == 0) && (stpropnci_state.lptd_value == 0x00)) {
              lptd_needed = true;
              stpropnci_state.lptd_removed = true;
              LOG_I("Disabling LPTD (no listen programmed)");
            } else if ((listen_cnt > 0) && stpropnci_state.lptd_removed) {
              lptd_needed = true;
              stpropnci_state.lptd_removed = false;
              LOG_I("Restoring LPTD (listen programmed)");
            }

            // Check if LA_SEL_INFO needs to be changed
            bool la_sel_info_needed = false;
            if (stpropnci_state.listen_tech_a_route != 0) {
              for (int i = 0; i < stpropnci_state.nb_ee_info; i++) {
                // Find route and check supported listen tech A protocols
                if (stpropnci_state.ee_info[i].nfcee_id ==
                    stpropnci_state.listen_tech_a_route) {
                  // If only Mifare supported
                  if (stpropnci_state.ee_info[i].la == NFC_PROTO_T2T_MASK) {
                    if (stpropnci_state.la_sel_info != 0x00) {
                      // Set LA_SEL_INFO = 0x00
                      LOG_I(
                          "Generating CORE_SET_CONFIG_CMD(LA_SEL_INFO = "
                          "0x00)");
                      stpropnci_state.la_sel_info = 0x00;
                      la_sel_info_needed = true;
                    }
                  } else if (stpropnci_state.la_sel_info == 0x00) {
                    // ISO-DEP supported, restore for DH if needed
                    if (stpropnci_state.la_sel_info_set_by_stack) {
                      stpropnci_state.la_sel_info =
                          stpropnci_state.la_sel_info_from_stack;
                    } else {
                      stpropnci_state.la_sel_info = 0x20;  // default value
                    }
                    LOG_I("Restoring CORE_SET_CONFIG_CMD(LA_SEL_INFO = 0x%02x)",
                          stpropnci_state.la_sel_info);
                    la_sel_info_needed = true;
                  }
                }
              }
            } else if (stpropnci_state.la_sel_info == 0x00) {
              // ISO-DEP supported, restore for DH if needed
              if (stpropnci_state.la_sel_info_set_by_stack) {
                stpropnci_state.la_sel_info =
                    stpropnci_state.la_sel_info_from_stack;
              } else {
                stpropnci_state.la_sel_info = 0x20;  // default value
              }
              LOG_I("Restoring CORE_SET_CONFIG_CMD(LA_SEL_INFO = 0x%02x)",
                    stpropnci_state.la_sel_info);
              la_sel_info_needed = true;
            }
            if (la_sel_info_needed || lptd_needed) {
              // Send CORE_SET_CONFIG_CMD with LA_SEL_INFO
              handled = stpropnci_send_core_set_config_for_disc(
                  la_sel_info_needed, lptd_needed);
            }
            break;
          } else if (mt == NCI_MT_NTF) {
            // Stop the field watchdog
            stpropnci_pump_watchdog_remove(WD_FIELD_ON_TOO_LONG);
            // Stop the pwr_mon watchdog
            stpropnci_pump_watchdog_remove(WD_ACTIVE_RW_TOO_LONG);
            stpropnci_state.pwr_mon_errorCount = 0;
          }
          break;

        case NCI_MSG_RF_INTF_ACTIVATED:
          if (mt == NCI_MT_NTF) {
            // Stop the field watchdog
            stpropnci_pump_watchdog_remove(WD_FIELD_ON_TOO_LONG);
            // Stop the pwr_mon watchdog
            stpropnci_pump_watchdog_remove(WD_ACTIVE_RW_TOO_LONG);
            stpropnci_state.pwr_mon_errorCount = 0;

            // Check if activated in reader mode
            if ((payload[6] < NCI_DISCOVERY_TYPE_LISTEN_A)) {
              stpropnci_state.is_reader_activation = true;
            } else {
              stpropnci_state.is_reader_activation = false;
            }

            // Check custom polling activation
            if (payload[6] == NFC_CUST_PASSIVE_POLL_MODE) {
              int len_tp = payload[9] - 2;
              uint8_t rf_tech_mode = NFC_DISCOVERY_TYPE_POLL_A;

              // Only send the prop NTF once
              if (!stpropnci_state.is_rf_intf_cust_tx) {
                // Send received RF_INTF_ACTIVATED_NTF as prop OID NTF to ST OEM
                // extensions
                NCI_MSG_BLD_HDR0(pp, NCI_MT_NTF, NCI_GID_PROP);
                NCI_MSG_BLD_HDR1(pp, ST_PROP_NCI_OID);
                paylen = pp++;
                UINT8_TO_STREAM(pp, ST_PROP_RF_INTF_ACTIV_CUST_POLL_NTF);
                ARRAY_TO_STREAM(pp, payload + 3, payload[2]);
                *paylen = pp - (paylen + 1);
                *buflen = pp - buf;
                // send it
                stpropnci_pump_post(MSG_DIR_TO_STACK, stpropnci_state.tmpbuff,
                                    *stpropnci_state.tmpbufflen, nullptr);
                stpropnci_state.is_rf_intf_cust_tx = true;
              }

              // reset pointer
              pp = buf;
              stpropnci_tmpbuff_reset();

              // Now we need to create STD RF_INTF_ACTIVATED_NTF
              if (payload[5] != NFC_PROTOCOL_UNKNOWN) {
                // Case CUST_POLL_STD_RESP
                rf_tech_mode = payload[10];
              } else {
                // Case CUST_POLL_NOSTD_RESP
                switch (payload[10]) {
                  case PROP_A_POLL:
                    rf_tech_mode = NFC_DISCOVERY_TYPE_POLL_A;
                    break;
                  case PROP_B_POLL:
                    rf_tech_mode = NFC_DISCOVERY_TYPE_POLL_B;
                    break;
                  case PROP_F_POLL:
                    rf_tech_mode = NFC_DISCOVERY_TYPE_POLL_F;
                    break;
                  case PROP_V_POLL:
                    rf_tech_mode = NFC_DISCOVERY_TYPE_POLL_V;
                    break;
                  case PROP_B_NOEOFSOF_POLL:
                    rf_tech_mode = NFC_DISCOVERY_TYPE_POLL_B;
                    break;
                  case PROP_B_NOSOF_POLL:
                    rf_tech_mode = NFC_DISCOVERY_TYPE_POLL_B;
                    break;
                  default:
                    LOG_E("Unknown RF tech mode: 0x%x", payload[10]);
                    break;
                }
              }

              NCI_MSG_BLD_HDR0(pp, NCI_MT_NTF, NCI_GID_RF_MANAGE);
              NCI_MSG_BLD_HDR1(pp, NCI_MSG_RF_INTF_ACTIVATED);
              paylen = pp++;

              UINT8_TO_STREAM(pp, payload[3]);    // 3 - RF disc id ID
              UINT8_TO_STREAM(pp, payload[4]);    // 4 - RF interface
              UINT8_TO_STREAM(pp, payload[5]);    // 5 - RF protocol
              UINT8_TO_STREAM(pp, rf_tech_mode);  // 6 - RF tech mode
              UINT8_TO_STREAM(pp, payload[7]);    // 7 - max data payload size
              UINT8_TO_STREAM(pp, payload[8]);    // 8 - init nb credits
              UINT8_TO_STREAM(pp, len_tp);        // 9 - length RF tech param
              ARRAY_TO_STREAM(pp, payload + 12,
                              len_tp);  // 10 - RF tech param
              UINT8_TO_STREAM(pp,
                              rf_tech_mode);  // 10+n - data ex tch and mode
              ARRAY_TO_STREAM(
                  pp, payload + 13 + len_tp,
                  payload[2] - 10 - len_tp);  // 11+n - remaining data

              *paylen = pp - (paylen + 1);
              *buflen = pp - buf;
              // send it
              handled =
                  stpropnci_pump_post(MSG_DIR_TO_STACK, stpropnci_state.tmpbuff,
                                      *stpropnci_state.tmpbufflen, nullptr);
            }
          }
          break;

        case NCI_MSG_RF_DEACTIVATE:
          if (mt == NCI_MT_CMD) {
            // If we sent RF data recently, ensure some time before
            // forwarding.
            if (stpropnci_state.ts_last_rf_tx.tv_sec != 0 ||
                stpropnci_state.ts_last_rf_tx.tv_nsec != 0) {
              struct timespec now;
              (void)clock_gettime(CLOCK_MONOTONIC, &now);

              // add 10ms to last TX
              stpropnci_state.ts_last_rf_tx.tv_nsec += 10000000LL;
              if (stpropnci_state.ts_last_rf_tx.tv_nsec >= 1000000000LL) {
                stpropnci_state.ts_last_rf_tx.tv_sec += 1;
                stpropnci_state.ts_last_rf_tx.tv_nsec -= 1000000000LL;
              }

              // check if this delay is already passed or not.
              if ((stpropnci_state.ts_last_rf_tx.tv_sec > now.tv_sec) ||
                  ((stpropnci_state.ts_last_rf_tx.tv_sec == now.tv_sec) &&
                   (stpropnci_state.ts_last_rf_tx.tv_nsec > now.tv_nsec))) {
                // We wait for the remaining time.
                long long remaining =
                    (stpropnci_state.ts_last_rf_tx.tv_sec - now.tv_sec) *
                    1000000000LL;
                remaining +=
                    stpropnci_state.ts_last_rf_tx.tv_nsec - now.tv_nsec;
                // in ms
                remaining /= 1000000LL;
                remaining += 1;
                LOG_D("Waiting for %d ms before sending the deactivate cmd",
                      (int)remaining);
                usleep(remaining * 1000);
              }

              // clear timestamp
              memset(&stpropnci_state.ts_last_rf_tx, 0,
                     sizeof(stpropnci_state.ts_last_rf_tx));
            }

            // Check if wait needed
            if (stpropnci_state.ts_last_rf_discovery.tv_sec != 0) {
              struct timespec now;
              (void)clock_gettime(CLOCK_MONOTONIC, &now);
              // add 20ms to last DISCOVERY
              stpropnci_state.ts_last_rf_discovery.tv_nsec += 20000000LL;
              // check for overflow
              if (stpropnci_state.ts_last_rf_discovery.tv_nsec >=
                  1000000000LL) {
                stpropnci_state.ts_last_rf_discovery.tv_sec += 1;
                stpropnci_state.ts_last_rf_discovery.tv_nsec -= 1000000000LL;
              }

              if ((now.tv_sec < stpropnci_state.ts_last_rf_discovery.tv_sec) ||
                  ((now.tv_sec ==
                    stpropnci_state.ts_last_rf_discovery.tv_sec) &&
                   (now.tv_nsec <
                    stpropnci_state.ts_last_rf_discovery.tv_nsec))) {
                struct timespec req;
                req.tv_sec =
                    stpropnci_state.ts_last_rf_discovery.tv_sec - now.tv_sec;
                if (stpropnci_state.ts_last_rf_discovery.tv_nsec >=
                    now.tv_nsec) {
                  req.tv_nsec = stpropnci_state.ts_last_rf_discovery.tv_nsec -
                                now.tv_nsec;
                } else {
                  req.tv_sec--;
                  req.tv_nsec = 1000000000LL +
                                stpropnci_state.ts_last_rf_discovery.tv_nsec -
                                now.tv_nsec;
                }
                LOG_D("Wait %ld.%09ld before sending RF_DISCOVER_CMD",
                      req.tv_sec, req.tv_nsec);
                (void)nanosleep(&req, nullptr);
              }
              // clear timestamp
              memset(&stpropnci_state.ts_last_rf_discovery, 0,
                     sizeof(stpropnci_state.ts_last_rf_discovery));
            }

            (void)clock_gettime(CLOCK_MONOTONIC,
                                &stpropnci_state.ts_last_rf_deactivate);

            // Check if RF_DEACTIVATE_CMD(idle)
            if (payload[3] == NCI_DEACTIVATE_TYPE_IDLE) {
              stpropnci_state.is_rfst_not_idle = false;
            }
          } else if (mt == NCI_MT_RSP) {
          } else if (mt == NCI_MT_NTF) {
            // save the timestamp
            (void)clock_gettime(CLOCK_MONOTONIC,
                                &stpropnci_state.ts_last_rf_deact_ntf);
          }
          break;

        case NCI_MSG_RF_FIELD:
          if (mt == NCI_MT_NTF) {
            if (payloadlen <= 3) {
              LOG_E("NCI_MSG_RF_FIELD length too short: %d", payloadlen);
              break;
            }
            if (stpropnci_state.use_field_on_too_long_timer &&
                payload[3] == 0x01) {
              // FIELD ON
              // This watchdog is started only if STNFC_REMOTE_FIELD_TIMER in
              // config file.
              if (HW_VERSION >= HW_VERSION_ST54J) {
                if (!stpropnci_pump_watchdog_add(WD_FIELD_ON_TOO_LONG, 20000)) {
                  LOG_E(
                      "Failed to add watchdog on NCI_MSG_RF_FIELD, "
                      "continue");
                }
              }
            } else {
              // FIELD OFF
              stpropnci_pump_watchdog_remove(WD_FIELD_ON_TOO_LONG);
            }
          }
          break;

        case NCI_MSG_RF_EE_ACTION:
          // In case of proprietary trigger, remap to standard AID trigger
          // and generate a custom ST notification.
          if (mt == NCI_MT_NTF) {
            if (payloadlen < 6) {
              LOG_E("NCI_MSG_RF_EE_ACTION length too short: %d", payloadlen);
              break;
            }
            if (payload[4] == 0x11) {
              // This is ST NFC custom trigger format with both AID and SW.
              // We generate a custom NCI NTF for extensions and
              // remap to regular AID trigger for the stack.

              // Generate the custom frame first.
              NCI_MSG_BLD_HDR0(pp, NCI_MT_NTF, NCI_GID_PROP);
              NCI_MSG_BLD_HDR1(pp, ST_PROP_NCI_OID);
              paylen = pp++;
              UINT8_TO_STREAM(pp, ST_PROP_NCI_NFCEE_ACTION_NTF_AID_WITH_SW);
              ARRAY_TO_STREAM(pp, payload + 3, payloadlen - 3);

              *paylen = pp - (paylen + 1);
              *buflen = pp - buf;
              // send it
              handled =
                  stpropnci_pump_post(MSG_DIR_TO_STACK, stpropnci_state.tmpbuff,
                                      *stpropnci_state.tmpbufflen, nullptr);
              if (!handled) {
                LOG_E(
                    "Failed to post notification, stop processing of "
                    "NFCEE_ACTION_NTF");
                break;
              }

              // reset pointer
              pp = buf;
              stpropnci_tmpbuff_reset();

              // Create fake notif with trigger = AID
              NCI_MSG_BLD_HDR0(pp, NCI_MT_NTF, NCI_GID_RF_MANAGE);
              NCI_MSG_BLD_HDR1(pp, NCI_MSG_RF_EE_ACTION);
              paylen = pp++;

              UINT8_TO_STREAM(pp, payload[3]);  // NFCEE ID
              UINT8_TO_STREAM(pp, 0x00);        // trigger: force AID
              ARRAY_TO_STREAM(pp, payload + 7,
                              payload[7] + 1);  // AID length + AID

              *paylen = pp - (paylen + 1);
              *buflen = pp - buf;
              // send it
              handled =
                  stpropnci_pump_post(MSG_DIR_TO_STACK, stpropnci_state.tmpbuff,
                                      *stpropnci_state.tmpbufflen, nullptr);
            }
          }
          break;

        case NCI_MSG_RF_EE_DISCOVERY_REQ:
          if (mt == NCI_MT_NTF) {
            uint8_t idx = 0;
            if (payloadlen <= NFC_EE_DISCOVER_ENTRY_LEN || payloadlen > sizeof(stpropnci_state.last_ee_discovery_req) || payloadlen < 4 + payload[3] * 5) {
              LOG_E("NCI_MSG_RF_EE_DISCOVERY_REQ length invalid: %d",
                    payloadlen);
              break;
            }
            // backup
            memcpy(stpropnci_state.last_ee_discovery_req, payload, payloadlen);
            stpropnci_state.last_ee_discovery_req_length = payloadlen;
            // parse
            for (int i = 0; i < payload[3]; i++) {
              idx = 0xFF;
              // Check if info for this NFCEE Id already stored
              for (int j = 0; j < stpropnci_state.nb_ee_info; j++) {
                if (stpropnci_state.ee_info[j].nfcee_id == payload[6 + i * 5]) {
                  idx = j;
                  break;
                }
              }
              if (idx == 0xFF) {
                if (stpropnci_state.nb_ee_info >= sizeof(stpropnci_state.ee_info)/sizeof(stpropnci_state.ee_info[0])) {
                  LOG_E("Too many NFCEEs in NCI_MSG_RF_EE_DISCOVERY_REQ");
                  break;
                }
                idx = stpropnci_state.nb_ee_info;
                stpropnci_state.ee_info[idx].nfcee_id = payload[6 + i * 5];
                stpropnci_state.nb_ee_info++;
              }
              if (payload[7 + i * 5] == NCI_DISCOVERY_TYPE_LISTEN_A) {
                if (payload[8 + i * 5] == ST_NCI_PROTOCOL_MIFARE) {
                  if (payload[4 + i * 5] == NFC_EE_DISC_OP_ADD) {
                    stpropnci_state.ee_info[idx].la |= NFC_PROTO_T2T_MASK;
                  } else {
                    stpropnci_state.ee_info[idx].la &= ~NFC_PROTO_T2T_MASK;
                  }
                } else if (payload[8 + i * 5] == NCI_PROTOCOL_ISO_DEP) {
                  if (payload[4 + i * 5] == NFC_EE_DISC_OP_ADD) {
                    stpropnci_state.ee_info[idx].la |= NFC_PROTO_T4T_MASK;
                  } else {
                    stpropnci_state.ee_info[idx].la &= ~NFC_PROTO_T4T_MASK;
                  }
                }
              } else if (payload[7 + i * 5] == NCI_DISCOVERY_TYPE_LISTEN_B) {
                if (payload[4 + i * 5] == NFC_EE_DISC_OP_ADD) {
                  stpropnci_state.ee_info[idx].lb |= NFC_PROTO_T4T_MASK;
                } else {
                  stpropnci_state.ee_info[idx].lb &= ~NFC_PROTO_T4T_MASK;
                }
              } else if (payload[7 + i * 5] == NCI_DISCOVERY_TYPE_LISTEN_F) {
                if (payload[4 + i * 5] == NFC_EE_DISC_OP_ADD) {
                  stpropnci_state.ee_info[idx].lf |= NFC_PROTO_T3T_MASK;
                } else {
                  stpropnci_state.ee_info[idx].lf &= ~NFC_PROTO_T3T_MASK;
                }
              }
            }
            LOG_D("nb_ee_info=0x%x", stpropnci_state.nb_ee_info);
            for (int i = 0; i < stpropnci_state.nb_ee_info; i++) {
              LOG_D("nfceeId=0x%x, la=0x%x, lb=0x%x, lf=0x%x",
                    stpropnci_state.ee_info[i].nfcee_id,
                    stpropnci_state.ee_info[i].la,
                    stpropnci_state.ee_info[i].lb,
                    stpropnci_state.ee_info[i].lf);
            }
          }
          break;

        default:
          // We are not interested in this one
          break;
      }

      break;

    case NCI_GID_EE_MANAGE:
      switch (oid) {
        case NCI_MSG_NFCEE_DISCOVER:
          if (mt == NCI_MT_CMD) {
            if (!stpropnci_state.exit_frame_cleared) {
              handled = stpropnci_prop_std_exitframe_clear_step1();
              stpropnci_state.exit_frame_cleared = true;
            }
          } else if (mt == NCI_MT_NTF) {
          }
          break;
        case NCI_MSG_NFCEE_MODE_SET:
          if (mt == NCI_MT_CMD) {
            if (payloadlen < 2) {
              LOG_E("NFCEE_MODE_SET_CMD length too short: %d", payloadlen);
              break;
            }
            LOG_I("NFCEE_MODE_SET_CMD: nfceeId=0x%x", payload[3]);
            // Get NFCEE ID
            if (payload[4] == 0x01) {
              stpropnci_state.wait_nfcee_ntf = true;
            }
            stpropnci_state.waiting_nfcee_id = payload[3];

            if (stpropnci_state.ts_last_nfcee_mode_set.tv_sec != 0) {
              struct timespec now;
              (void)clock_gettime(CLOCK_MONOTONIC, &now);

              // add 20ms to last MODE SET
              stpropnci_state.ts_last_nfcee_mode_set.tv_nsec += 20000000LL;
              // check for overflow
              if (stpropnci_state.ts_last_nfcee_mode_set.tv_nsec >=
                  1000000000LL) {
                stpropnci_state.ts_last_nfcee_mode_set.tv_sec += 1;
                stpropnci_state.ts_last_nfcee_mode_set.tv_nsec -= 1000000000LL;
              }

              if ((now.tv_sec <
                   stpropnci_state.ts_last_nfcee_mode_set.tv_sec) ||
                  ((now.tv_sec ==
                    stpropnci_state.ts_last_nfcee_mode_set.tv_sec) &&
                   (now.tv_nsec <
                    stpropnci_state.ts_last_nfcee_mode_set.tv_nsec))) {
                struct timespec req;
                req.tv_sec =
                    stpropnci_state.ts_last_nfcee_mode_set.tv_sec - now.tv_sec;
                if (stpropnci_state.ts_last_nfcee_mode_set.tv_nsec >=
                    now.tv_nsec) {
                  req.tv_nsec = stpropnci_state.ts_last_nfcee_mode_set.tv_nsec -
                                now.tv_nsec;
                } else {
                  req.tv_sec--;
                  req.tv_nsec = 1000000000LL +
                                stpropnci_state.ts_last_nfcee_mode_set.tv_nsec -
                                now.tv_nsec;
                }
                LOG_D("Wait %ld.%09ld before sending NFCEE_MODE_SET_CMD",
                      req.tv_sec, req.tv_nsec);
                (void)nanosleep(&req, nullptr);
              }
              // clear timestamp
              memset(&stpropnci_state.ts_last_nfcee_mode_set, 0,
                     sizeof(stpropnci_state.ts_last_nfcee_mode_set));
            }
            (void)clock_gettime(CLOCK_MONOTONIC,
                                &stpropnci_state.ts_last_nfcee_mode_set);
          } else if (mt == NCI_MT_RSP) {
          } else if (mt == NCI_MT_NTF) {
            LOG_I("NFCEE_MODE_SET_NTF: status=0x%x", payload[3]);
            if (payload[3] == 0x00) {
              // activation
              if (stpropnci_state.wait_nfcee_ntf) {
                stpropnci_state
                    .active_nfcee_ids[stpropnci_state.nb_active_nfcees] =
                    stpropnci_state.waiting_nfcee_id;
                stpropnci_state.nb_active_nfcees++;
                if (stpropnci_state.waiting_nfcee_id == 0x86) {
                  // Calling NFCEE_POWER_AND_LINK_CTRL_CMD to set SWP always ON
                  // Create fake notif with trigger = AID
                  NCI_MSG_BLD_HDR0(pp, NCI_MT_CMD, NCI_GID_EE_MANAGE);
                  NCI_MSG_BLD_HDR1(pp, NCI_MSG_NFCEE_POWER_LINK_CTRL);
                  paylen = pp++;

                  UINT8_TO_STREAM(
                      pp, stpropnci_state.waiting_nfcee_id);  // NFCEE ID
                  UINT8_TO_STREAM(pp, 0x03);  // trigger: force AID

                  *paylen = pp - (paylen + 1);
                  *buflen = pp - buf;
                  // send it
                  (void)stpropnci_pump_post(
                      MSG_DIR_TO_NFCC, stpropnci_state.tmpbuff,
                      *stpropnci_state.tmpbufflen, stpropnci_cb_block_rsp);
                }
              } else {
                // deactivation
                for (int i = 0; i < stpropnci_state.nb_active_nfcees; i++) {
                  if (stpropnci_state.active_nfcee_ids[i] ==
                      stpropnci_state.waiting_nfcee_id) {
                    for (int j = i; j < stpropnci_state.nb_active_nfcees - 1;
                         j++) {
                      stpropnci_state.active_nfcee_ids[j] =
                          stpropnci_state.active_nfcee_ids[j + 1];
                    }
                    stpropnci_state.nb_active_nfcees--;
                  }
                }
              }
            }
            stpropnci_state.wait_nfcee_ntf = false;
            if (stpropnci_state.is_ese_stuck) {
              // Drop NTF due to handle recovery
              handled = true;
            }
          }
          break;
        case NCI_MSG_NFCEE_POWER_LINK_CTRL:
          NCI_MSG_BLD_HDR0(pp, NCI_MT_RSP, NCI_GID_EE_MANAGE);
          NCI_MSG_BLD_HDR1(pp, NCI_MSG_NFCEE_POWER_LINK_CTRL);
          paylen = pp++;
          UINT8_TO_STREAM(pp, NFC_STATUS_OK);  // NFCEE ID

          *paylen = pp - (paylen + 1);
          *buflen = pp - buf;
          // send it
          handled =
              stpropnci_pump_post(MSG_DIR_TO_STACK, stpropnci_state.tmpbuff,
                                  *stpropnci_state.tmpbufflen, nullptr);
          break;
        default:
          break;
      }
      break;

    default:
      // Unexpected GID, unhandled.
      LOG_E("Unexpected GID: 0x%02hhx", gid);
      break;
  }

  return handled;
}

/*******************************************************************************
**
** Function         stpropnci_process_core_reset_ntf
**
** Description      Save the information from a core reset ntf (chip type, fw
*version, ...)
**
** Returns          n/a
**
*******************************************************************************/
static void stpropnci_process_core_reset_ntf(const uint8_t *payload,
                                             const uint16_t payloadlen) {
  if (payloadlen <= 8) {
    LOG_E("CORE_RESET_NTF length too short: %d", payloadlen);
    return;
  }

  // CORE_RESET_NTF ; copy the manuf data in the structure
  uint8_t trigger = payload[3];
  uint8_t manuf_id = payload[6];
  uint8_t manuf_len = payload[7];

  if (payloadlen < 8 + manuf_len || manuf_len == 0) {
    LOG_E("CORE_RESET_NTF length mismatch or invalid manuf_len: payloadlen=%d, manuf_len=%d", payloadlen, manuf_len);
    return;
  }

  if (manuf_id != 0x02) {
    LOG_E("CORE_RESET_NTF ignored, not ST: %02hhx", manuf_id);
    return;
  }

  switch (trigger) {
    case 0x00:
      // Unrecoverable error -- this may be forged message, ignore it
      break;
    case 0xA0:  // after PROP_SET_NFC_MODE
      switch (payload[7 + manuf_len]) {
        case 0x00:
          stpropnci_state.clf_mode = stpropnci_state::CLF_MODE_ROUTER_DISABLED;
          break;
        case 0x01:
          stpropnci_state.clf_mode = stpropnci_state::CLF_MODE_ROUTER_ENABLED;
          break;
        case 0x02:
          stpropnci_state.clf_mode =
              stpropnci_state::CLF_MODE_ROUTER_USBCHARGING;
          break;
        default:
          // Unexpected trigger, ignore
          LOG_E("Unexpected mode: 0x%02hhx", payload[7 + manuf_len]);
          break;
      }
      [[fallthrough]];  // also save FW information
    case 0x01:          // end of boot
    case 0x02:          // after core_reset_cmd
      stpropnci_state.manu_specific_info_len = manuf_len;
      if (manuf_len > sizeof(stpropnci_state.manu_specific_info)) {
        stpropnci_state.manu_specific_info_len =
            sizeof(stpropnci_state.manu_specific_info);
      }
      memcpy(stpropnci_state.manu_specific_info, &payload[8],
             stpropnci_state.manu_specific_info_len);
      if (IS_FW_DEBUG()) {
        std::string lvl = stpropnci_cfg_read_value(STPROPNCI_CFG_FW_DEBUG_GEN);
        const char *c = lvl.c_str();
        if (*c != '\0') {
          if (*c < '0' || *c > '9') {
            LOG_E("Invalid integer value: %s", lvl.c_str());
            stpropnci_state.gen_for_dbg_fw = 0;
          } else {
            stpropnci_state.gen_for_dbg_fw = *c - '0';
          }
        }
        LOG_D("Debug FW detected, using generation: %d", FW_DEBUG_GET_GEN());
      }
      // Manage WA for TER 30479
      if (GET_FW_GEN() < 3) {
        stpropnci_state.need_wa_for_ter30479 = true;
      } else if (IS_FW_GEN_3() && (FW_VERSION_MINOR <= 0x08)) {
        // TER 30479 implemented from FW 2.9
        stpropnci_state.need_wa_for_ter30479 = true;
      }

      break;
    case 0xA2:  // Loader mode
      stpropnci_state.clf_mode = stpropnci_state::CLF_MODE_LOADER;
      break;
    default:
      // Unexpected trigger, ignore
      LOG_E("Unexpected trigger: 0x%02hhx", trigger);
      break;
  }
  // Done
}

/*******************************************************************************
**
** Function         stpropnci_send_core_reset_ntf_recovery
**
** Description      Generic method to build and post a simple core reset
*notification
**                  with an abnormal status code, so the stack will trigger a
*recovery.
**
** Returns          true if the message was posted, false otherwise.
**
*******************************************************************************/
bool stpropnci_send_core_reset_ntf_recovery(uint8_t hint) {
  bool handled = false;
  uint8_t *buf = stpropnci_state.tmpbuff;
  uint16_t *buflen = stpropnci_state.tmpbufflen;
  uint8_t *pp = buf, *paylen;

  stpropnci_tmpbuff_reset();

  LOG_I("Generating a CORE_RESET_NTF (hint: %02hhx)", hint);

  stpropnci_state.nfc_recovery_hint = hint;
  stpropnci_state.nfc_recovery = true;

  // Send CORE_RESET_CMD to NFCC
  NCI_MSG_BLD_HDR0(pp, NCI_MT_CMD, NCI_GID_CORE);
  NCI_MSG_BLD_HDR1(pp, NCI_MSG_CORE_RESET);
  paylen = pp++;

  UINT8_TO_STREAM(pp, 0x01);

  *paylen = pp - (paylen + 1);
  *buflen = pp - buf;
  // send
  handled = stpropnci_pump_post(MSG_DIR_TO_NFCC, stpropnci_state.tmpbuff,
                                *stpropnci_state.tmpbufflen,
                                stpropnci_cb_core_reset_rsp);

  return handled;
}

/*******************************************************************************
**
** Function         stpropnci_cb_core_reset_rsp
**
** Description      CORE_RESET_RSP, send NTF to stack
**
**
** Returns          true if success
**
*******************************************************************************/
static bool stpropnci_cb_core_reset_rsp(
    __attribute__((unused)) bool dir_from_upper, const uint8_t *payload,
    const uint16_t payloadlen, __attribute__((unused)) uint8_t mt,
    __attribute__((unused)) uint8_t gid, __attribute__((unused)) uint8_t oid) {
  bool handled = false;
  uint8_t *buf = stpropnci_state.tmpbuff;
  uint16_t *buflen = stpropnci_state.tmpbufflen;
  uint8_t *pp = buf, *paylen;

  stpropnci_tmpbuff_reset();

  NCI_MSG_BLD_HDR0(pp, NCI_MT_NTF, NCI_GID_CORE);
  NCI_MSG_BLD_HDR1(pp, NCI_MSG_CORE_RESET);
  paylen = pp++;

  // use hint if it falls in the For Proprietary Use range, otherwise reset
  // trigger 0.
  UINT8_TO_STREAM(pp, stpropnci_state.nfc_recovery_hint >= 0xA0
                          ? stpropnci_state.nfc_recovery_hint
                          : 0x00);
  UINT8_TO_STREAM(pp, 0x01);  // configuration status
  UINT8_TO_STREAM(pp, 0x20);  // NCI version
  UINT8_TO_STREAM(pp, 0x02);  // Manuf ID
  UINT8_TO_STREAM(pp, 0x00);  // Manuf Data len

  *paylen = pp - (paylen + 1);
  *buflen = pp - buf;
  // send it back
  handled = stpropnci_pump_post(MSG_DIR_TO_STACK, stpropnci_state.tmpbuff,
                                *stpropnci_state.tmpbufflen, nullptr);

  return handled;
}

/*******************************************************************************
**
** Function         stpropnci_cb_passthrough_rsp
**
** Description      If we let a command passthrough, let the rsp as well.
**
** Returns          true
**
*******************************************************************************/
bool stpropnci_cb_passthrough_rsp(__attribute__((unused)) bool dir_from_upper,
                                  const uint8_t *payload,
                                  const uint16_t payloadlen,
                                  __attribute__((unused)) uint8_t mt,
                                  __attribute__((unused)) uint8_t gid,
                                  __attribute__((unused)) uint8_t oid) {
  return stpropnci_pump_post(MSG_DIR_TO_STACK, payload, payloadlen, nullptr);
}

/*******************************************************************************
**
** Function         stpropnci_cb_block_rsp
**
** Description      For commands generated in this lib, block corresponding
*responses.
**
** Returns          true
**
*******************************************************************************/
bool stpropnci_cb_block_rsp(__attribute__((unused)) bool dir_from_upper,
                            __attribute__((unused)) const uint8_t *payload,
                            __attribute__((unused)) const uint16_t payloadlen,
                            __attribute__((unused)) uint8_t mt,
                            __attribute__((unused)) uint8_t gid,
                            __attribute__((unused)) uint8_t oid) {
  // Drop this response, don t forward.
  return true;
}

/*******************************************************************************
**
** Function         stpropnci_send_core_set_config_for_disc
**
** Description      Send LA_SEL_INFO to the NFCC
**
** Returns          true if the message was posted, false otherwise.
**
*******************************************************************************/
bool stpropnci_send_core_set_config_for_disc(bool la_sel_info, bool lptd) {
  bool handled = false;
  uint8_t *buf = stpropnci_state.tmpbuff;
  uint16_t *buflen = stpropnci_state.tmpbufflen;
  uint8_t *pp = buf, *paylen, *p_nb_param, nb_param = 0;

  stpropnci_tmpbuff_reset();

  NCI_MSG_BLD_HDR0(pp, NCI_MT_CMD, NCI_GID_CORE);
  NCI_MSG_BLD_HDR1(pp, NCI_MSG_CORE_SET_CONFIG);
  paylen = pp++;

  p_nb_param = pp++;
  if (la_sel_info) {
    UINT8_TO_STREAM(pp, NFC_PMID_LA_SEL_INFO);
    UINT8_TO_STREAM(pp, NCI_PARAM_LEN_LA_SEL_INFO);
    UINT8_TO_STREAM(pp, stpropnci_state.la_sel_info);
    nb_param += 1;
  }
  if (lptd) {
    UINT8_TO_STREAM(pp, ST_NCI_PARAM_ID_DIS_LPTD);
    UINT8_TO_STREAM(pp, 0x01);
    UINT8_TO_STREAM(pp, stpropnci_state.lptd_removed ? 0x01 : 0x00);
    nb_param += 1;
  }
  *p_nb_param = nb_param;

  *paylen = pp - (paylen + 1);
  *buflen = pp - buf;
  // send it back
  handled = stpropnci_pump_post(MSG_DIR_TO_NFCC, stpropnci_state.tmpbuff,
                                *stpropnci_state.tmpbufflen,
                                stpropnci_cb_proc_set_config_for_disc_rsp);

  return handled;
}

/*******************************************************************************
**
** Function         stpropnci_cb_proc_set_config_for_disc_rsp
**
** Description      Process the response from
* CORE_SETC_CONFIG_CMD(LA_SEL_INFO)
**
** Returns          true if the response was handled and shall not be fwded.
**
*******************************************************************************/
static bool stpropnci_cb_proc_set_config_for_disc_rsp(bool dir_from_upper,
                                                      const uint8_t *payload,
                                                      const uint16_t payloadlen,
                                                      uint8_t mt, uint8_t gid,
                                                      uint8_t oid) {
  return stpropnci_pump_post(MSG_DIR_TO_NFCC, stpropnci_state.rf_disc_cmd,
                             stpropnci_state.rf_disc_cmd_length, nullptr);
}

/*******************************************************************************
**
** Function         stpropnci_prop_std_exitframe_is_supported
**
** Description      Check if FW supports feature custom poll & exit frame
**
** Returns          true if supported
**
*******************************************************************************/
static bool stpropnci_prop_std_exitframe_is_supported() {
  int fw_gen = GET_FW_GEN();

  if (stpropnci_state.manu_specific_info_len == 0) {
    LOG_D("No information on firmware, try anyway.");
    return true;
  }

  if (fw_gen <= 2) {
    // Too old, no support
    return false;
  } else if (fw_gen > 3) {
    // Future versions will support
    return true;
  } else if (IS_HW_54L_FAMILY() && (FW_VERSION_MAJOR == 0x02)) {
    // 54L supports since 2.6
    if (FW_VERSION_MINOR <= 0x05) {
      return false;
    } else {
      return true;
    }
  } else {
    // in case a gen 3 FW on new HW, it will be supported.
    return true;
  }
}

/*******************************************************************************
**
** Function         stpropnci_prop_std_exitframe_clear_step1
**
** Description      Send an empty exit frame to clear any remaining state
**
** Returns          always true
**
*******************************************************************************/
bool stpropnci_prop_std_exitframe_clear_step1() {
  uint8_t *buf = stpropnci_state.tmpbuff;
  uint16_t *buflen = stpropnci_state.tmpbufflen;
  uint8_t *pp = buf, *paylen;

  stpropnci_tmpbuff_reset();

  if (!stpropnci_prop_std_exitframe_is_supported()) {
    LOG_I("Exit Frame table not supported, skip clearing");
    return stpropnci_prop_std_exitframe_clear_sendeediscover();
  }

  NCI_MSG_BLD_HDR0(pp, NCI_MT_CMD, NCI_GID_PROP);
  NCI_MSG_BLD_HDR1(pp, ST_NCI_MSG_PROP_RF_SET_OBSERVE_MODE_EXIT_FRAME);
  paylen = pp++;
  UINT8_TO_STREAM(pp, 0x00);  // no more
  UINT8_TO_STREAM(pp, 0x03);  // 3E8 timeout (1000 --> 1 sec)
  UINT8_TO_STREAM(pp, 0xE8);
  UINT8_TO_STREAM(pp, 0x00);  // 0 entry in the table

  // Update the pending fields
  *paylen = pp - (paylen + 1);
  *buflen = pp - buf;

  return stpropnci_pump_post(MSG_DIR_TO_NFCC, stpropnci_state.tmpbuff,
                             *stpropnci_state.tmpbufflen,
                             stpropnci_prop_std_exitframe_clear_step2);
}

/*******************************************************************************
**
** Function         stpropnci_prop_std_exitframe_clear_step2
**
** Description      send an empty exit frame table if supported, then
**                  send the NFCEE_DISCOVER_CMD we intercepted
**
** Returns          bool
**
*******************************************************************************/
static bool stpropnci_prop_std_exitframe_clear_step2(bool dir_from_upper,
                                                     const uint8_t *payload,
                                                     const uint16_t payloadlen,
                                                     uint8_t mt, uint8_t gid,
                                                     uint8_t oid) {
  if (payload[3] != NCI_STATUS_OK) {
    LOG_E("Clearing Exit Frame table failed, continue sequence anyway");
  }
  return stpropnci_prop_std_exitframe_clear_sendeediscover();
}

/*******************************************************************************
**
** Function         stpropnci_prop_std_exitframe_clear_sendeediscover
**
** Description      send an empty exit frame table if supported, then
**                  send the NFCEE_DISCOVER_CMD we intercepted
**
** Returns          bool
**
*******************************************************************************/
static bool stpropnci_prop_std_exitframe_clear_sendeediscover() {
  uint8_t *buf = stpropnci_state.tmpbuff;
  uint16_t *buflen = stpropnci_state.tmpbufflen;
  uint8_t *pp = buf;

  stpropnci_tmpbuff_reset();

  // Prepare the NFCEE_DISCOVER_CMD
  NCI_MSG_BLD_HDR0(pp, NCI_MT_CMD, NCI_GID_EE_MANAGE);
  NCI_MSG_BLD_HDR1(pp, NCI_MSG_NFCEE_DISCOVER);
  UINT8_TO_STREAM(pp, 0x00);  // no payload

  // Update the pending fields
  *buflen = pp - buf;

  // send to NFCC and forward response to stack directly
  return stpropnci_pump_post(MSG_DIR_TO_NFCC, stpropnci_state.tmpbuff,
                             *stpropnci_state.tmpbufflen,
                             stpropnci_cb_passthrough_rsp);
}

/*******************************************************************************
**
** Function         stpropnci_prop_std_insert_blocked_routes
**
** Description      send an empty exit frame table if supported, then
**                  send the NFCEE_DISCOVER_CMD we intercepted
**
** Returns          bool
**
*******************************************************************************/
static void stpropnci_prop_std_insert_blocked_routes(bool need_iso_dh,
                                                     bool need_block_mifare,
                                                     uint16_t idx,
                                                     uint16_t len) {
  uint8_t *pp = stpropnci_state.tmpbuff;
  uint16_t *buflen = stpropnci_state.tmpbufflen;
  uint16_t rem_len = len - idx;
  uint16_t tech_idx = 0;
  uint8_t temp[rem_len];

  // if we are not adding at the end of the message, move the remaining data
  // after the entry.
  if (rem_len) memcpy(temp, &pp[idx], rem_len);

  if (need_iso_dh) {
    LOG_D("Inserting blocked ISO-DEP to DH route at idx %d, rem_len=%d", idx,
          rem_len);
    // Update payload length
    pp[2] += 5;
    // Update nb config
    pp[4]++;

    pp[idx] = NFC_ROUTE_TAG_PROTO | NCI_ROUTE_QUAL_BLOCK_ROUTE;
    pp[idx + 1] = 3;
    pp[idx + 2] = 0x00;  // DH
    pp[idx + 3] = 0x00;  // power state
    pp[idx + 4] = NFC_PROTOCOL_ISO_DEP;

    tech_idx = 5;
  }
  if (need_block_mifare) {
    LOG_D("Inserting blocked MIFARE route at idx %d, rem_len=%d",
          (idx + tech_idx), rem_len);
    // Update payload length
    pp[2] += 5;
    // Update nb config
    pp[4]++;

    pp[idx + tech_idx] = NFC_ROUTE_TAG_PROTO | NCI_ROUTE_QUAL_BLOCK_ROUTE;
    pp[idx + tech_idx + 1] = 3;
    pp[idx + tech_idx + 2] = stpropnci_state.block_mifare_route;
    pp[idx + tech_idx + 3] = 0x00;  // power state
    pp[idx + tech_idx + 4] = ST_NCI_PROTOCOL_MIFARE;

    tech_idx += 5;
  }

  if (rem_len) memcpy(&pp[idx + tech_idx], temp, rem_len);

  *buflen = (tech_idx + len);
}

/*******************************************************************************
**
** Function         stpropnci_prop_std_add_new_rt_cmd_cb
**
** Description      send an empty exit frame table if supported, then
**                  send the NFCEE_DISCOVER_CMD we intercepted
**
** Returns          bool
**
*******************************************************************************/
static bool stpropnci_prop_std_add_new_rt_cmd_cb(bool dir_from_upper,
                                                 const uint8_t *payload,
                                                 const uint16_t payloadlen,
                                                 uint8_t mt, uint8_t gid,
                                                 uint8_t oid) {
  // Need to send a new RT cmd
  uint8_t *buf = stpropnci_state.tmpbuff;
  uint16_t *buflen = stpropnci_state.tmpbufflen;
  uint8_t *pp = buf, *paylen;
  // Send CMD to reset eSE
  NCI_MSG_BLD_HDR0(pp, NCI_MT_CMD, NCI_GID_RF_MANAGE);
  NCI_MSG_BLD_HDR1(pp, NCI_MSG_RF_SET_ROUTING);
  paylen = pp++;
  // more
  UINT8_TO_STREAM(pp, 0x00);
  // nb config
  UINT8_TO_STREAM(pp, stpropnci_state.data_next_table_len / 5);
  // Stored data
  ARRAY_TO_STREAM(pp, stpropnci_state.data_next_table,
                  stpropnci_state.data_next_table_len);

  *paylen = pp - (paylen + 1);
  *buflen = pp - buf;

  stpropnci_prop_std_insert_blocked_routes(
      stpropnci_state.need_iso_dh_next, stpropnci_state.need_block_mifare_next,
      5, *buflen);

  stpropnci_state.need_iso_dh = false;
  stpropnci_state.need_iso_dh_next = false;
  stpropnci_state.need_block_mifare_next = false;

  // Update available size in routing table (remove payload added here)
  stpropnci_state.rt_free_size -= (*buflen - 5);
  LOG_D("Sent %d bytes, available size in RT=%d", (*buflen - 5),
        stpropnci_state.rt_free_size);

  // send it back
  return stpropnci_pump_post(MSG_DIR_TO_NFCC, stpropnci_state.tmpbuff,
                             *stpropnci_state.tmpbufflen,
                             stpropnci_cb_passthrough_rsp);
}
