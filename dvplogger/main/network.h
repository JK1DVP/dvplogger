/*
 * dvplogger - field companion for ham radio operator
 * dvplogger - アマチュア無線家のためのフィールド支援ツール
 * Copyright (c) 2021-2026 Eiichiro Araki
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef FILE_NETWORK_H
#define FILE_NETWORK_H
void init_multiwifi() ;
void print_wifiinfo() ;
void localip_to_string(char *buf);
void init_network() ;
int check_wifi() ;
void service_network_background();
void network_display_error(const char *message);
bool network_external_service_ready(uint32_t delay_ms);
bool network_ntp_started();
bool network_ntp_synced();
void set_wifi_enabled(int enabled);
bool multiwifi_addap(const char *ssid, const char *passwd);
void wifi_select_step(int direction);
bool wifi_select_enter(); // true: move to password field
bool wifi_select_cancel();
void wifi_cancel_password();
void wifi_select_service(bool ssid_focused);
void wifi_select_finish_edit();
int println_tcpserver(void *arg,const char *s);
void ftp_service_loop();

#endif
