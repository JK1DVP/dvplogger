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

#ifndef FILE_WEB_SERVER_H
#define FILE_WEB_SERVER_H
void init_webserver();
void suspend_webserver_for_flash();
void resume_webserver_after_flash();
void process_web_terminal_log_queue();
void process_web_callhist_load();
void process_web_bandmap();
void process_web_ui_queue();
void process_web_prepared_export_job();
void process_web_filelist_job();

// Contest runtime preset helpers used by keyboard/terminal contest switching.
bool save_contest_runtime_preset(const char *contest_name);
bool save_selected_contest_messages();
void capture_default_contest_messages();
const char *default_contest_setting_value(const char *value);
bool apply_contest_runtime_preset(const char *contest_name);
bool get_contest_runtime_sent_exch(const char *contest_name,
                                   char *out, size_t out_size);
bool get_contest_runtime_dupe_mask(const char *contest_name, int *mask);
// Refresh CONTEST.TXT once before a MAKEDUPE pass.  Per-QSO lookups use RAM.
void reload_contest_runtime_presets();
void finish_contest_runtime_presets();
// True while the /op precheck owns or awaits the exact-query slot.
bool web_op_precheck_busy();
#endif
