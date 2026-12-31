#include "localization.h"

namespace {

using StringMap = std::map<std::wstring, std::wstring>;

StringMap BuildBaseEnglishStrings() {
    return {
        {L"app_title", L"PrtEasyServer - Windows Network Print Server"},
        {L"tab_server", L"Server"},
        {L"tab_test", L"Test Tools"},
        {L"tab_settings", L"Settings"},
        {L"frame_config", L"Printer Configuration"},
        {L"config_hint", L"You can add multiple printer entries. Each entry listens on its own RAW port."},
        {L"label_installed_printer", L"Installed printer"},
        {L"label_raw_port", L"RAW port"},
        {L"label_web_port", L"Web port"},
        {L"web_port_hint", L"When set to 80, other PCs can open the setup page directly by IP."},
        {L"button_add", L"Add"},
        {L"button_add_group", L"Add a row"},
        {L"button_update", L"Update"},
        {L"button_update_group", L"Update row"},
        {L"button_modify_group", L"Modify selected"},
        {L"button_remove", L"Remove"},
        {L"button_remove_group", L"Remove row"},
        {L"button_refresh_printers", L"Refresh printers"},
        {L"button_save", L"Save settings"},
        {L"button_start", L"Start server"},
        {L"button_stop", L"Stop server"},
        {L"button_open_web", L"Open web page"},
        {L"button_add_startup", L"Add"},
        {L"button_remove_startup", L"Remove"},
        {L"column_printer", L"Printer"},
        {L"column_port", L"Port"},
        {L"frame_server_control", L"Server Control"},
        {L"frame_autostart", L"Windows Startup"},
        {L"frame_server_logs", L"Server Logs"},
        {L"button_open_log_folder", L"Open Log Folder"},
        {L"log_open_folder_failed", L"Failed to open the log folder."},
        {L"status_running", L"[OK] Server is running"},
        {L"status_stopped", L"[STOP] Server is stopped"},
        {L"startup_enabled", L"[OK] Added to Windows startup"},
        {L"startup_disabled", L"[STOP] Windows startup disabled"},
        {L"status_web_url", L"Web page"},
        {L"status_ports", L"RAW ports"},
        {L"status_printer_count", L"Configured printers"},
        {L"frame_test_config", L"Connection Test"},
        {L"label_test_port", L"Test port"},
        {L"button_test_connection", L"Test connect"},
        {L"button_send_sample", L"Send sample"},
        {L"frame_test_logs", L"Test Logs"},
        {L"test_intro", L"Use localhost to verify the RAW listener for one configured port."},
        {L"frame_app_settings", L"Application Settings"},
        {L"setting_minimize_to_tray", L"Minimize to the system tray when closing the window"},
        {L"setting_enable_lpd", L"Enable the LPD listener (RFC 1179) for legacy clients"},
        {L"label_lpd_port", L"LPD port"},
        {L"setting_enable_mdns", L"Advertise printers over mDNS (Bonjour) discovery"},
        {L"setting_enable_update_check", L"Check for updates automatically at startup"},
        {L"log_update_check_disabled", L"Automatic update check is disabled (enable it in Settings)."},
        {L"frame_language", L"Language"},
        {L"label_language", L"Interface language"},
        {L"button_apply_language", L"Apply language"},
        {L"language_option_zh_cn", L"Simplified Chinese"},
        {L"language_option_tw", L"繁體中文"},
        {L"language_option_en", L"English"},
        {L"frame_about", L"About"},
        {L"about_text", L"PrtEasyServer - Windows Network Print Server\r\nVersion 2.4.2.1\r\n\r\nC++ x64 edition for Windows 7 / 10 / 11.\r\nSupports RAW 9100 print sharing and a built-in setup web page."},
        {L"tray_show_window", L"Show Window"},
        {L"tray_hide_window", L"Hide Window"},
        {L"tray_quit", L"Quit"},
        {L"message_select_printer", L"Please select an installed printer first."},
        {L"message_invalid_raw_port", L"RAW port must be between 1 and 65535."},
        {L"message_invalid_web_port", L"Web port must be between 1 and 65535."},
        {L"message_duplicate_port", L"Each printer must use a different RAW port."},
        {L"message_save_failed", L"Failed to save config.json."},
        {L"label_log_level", L"Log detail level"},
        {L"log_level_concise", L"Concise (results only)"},
        {L"log_level_normal", L"Standard"},
        {L"log_level_verbose", L"Verbose (all details)"},
        {L"message_start_server_first", L"Start the server first."},
        {L"message_invalid_test_port", L"Please enter a valid test port."},
        {L"message_language_save_failed", L"Failed to save the language setting."},
        {L"installer_success_title", L"Setup Complete"},
        {L"installer_success_message", L"Printer queue \"__PRINTER_NAME__\" is ready."},
        {L"installer_missing_title", L"Driver Not Found"},
        {L"installer_missing_message", L"The printer port was created, but the matching driver was not found. Please finish the Add Printer wizard manually.\n\nDetails were logged to: __SETUP_LOG_PATH__"},
        {L"installer_queue_failed_title", L"Finish Setup Manually"},
        {L"installer_queue_failed_message", L"The driver package was found, but the printer queue could not be created automatically. The Add Printer window will open now."},
        {L"installer_error_extract_archive", L"Unable to extract the driver archive."},
        {L"installer_error_create_port", L"Failed to create printer port: "},
        {L"installer_extract_script_failed", L"Failed to extract embedded PowerShell script."},
        {L"installer_batch_failed", L"Installer failed. ErrorLevel=%ERR%"},
        {L"elevation_prompt_title", L"Administrator privileges required"},
        {L"elevation_prompt_text", L"Installing printer drivers and creating printer ports requires administrator privileges.\nRestart this program as administrator?"},
        {L"installer_request_admin", L"Requesting administrator privileges (confirm the UAC prompt)..."},
        {L"installer_elevation_cancelled", L"Administrator privileges were not granted; installation cancelled."},
        {L"log_added_printer", L"Added printer entry: %s -> %d"},
        {L"log_updated_printer", L"Updated printer entry: %s -> %d"},
        {L"log_removed_printer", L"Removed printer entry: %s"},
        {L"log_saved_config", L"Saved configuration to: %s"},
        {L"log_start_done", L"Start request completed."},
        {L"log_start_failed", L"Server start failed."},
        {L"log_stop_done", L"Stop request completed."},
        {L"log_restarting_for_config", L"Applying new configuration; restarting the server..."},
        {L"log_restart_done", L"Server restarted with the new configuration."},
        {L"log_restart_failed", L"Server restart failed; the server is stopped. Check the ports and configuration."},
        {L"message_restart_failed", L"Server restart failed after saving. The server is now stopped; check the port and configuration."},
        {L"log_testing", L"Testing localhost:%d ..."},
        {L"log_test_ok", L"[TEST OK] %s"},
        {L"log_test_fail", L"[TEST FAIL] %s"},
        {L"log_language_restart", L"Language applied. Restarting the application..."},
        {L"log_auto_starting", L"Printer configuration found. Starting the server automatically..."},
        {L"log_no_printers_for_autostart", L"No configured printers were found, so auto-start was skipped."},
        {L"log_hidden_to_tray", L"Window hidden to the system tray."},
        {L"log_startup_added", L"Added to Windows startup."},
        {L"log_startup_removed", L"Removed from Windows startup."},
        {L"log_startup_add_failed", L"Failed to add the Windows startup entry: %s"},
        {L"log_startup_remove_failed", L"Failed to remove the Windows startup entry: %s"},
        {L"web_title", L"PrtEasyServer Printer Setup"},
        {L"web_eyebrow", L"PRTEASYSERVER SERVICE"},
        {L"web_heading", L"Windows Network Print Server"},
        {L"web_intro_1", L"This Windows PC is sharing local printers over RAW 9100 TCP/IP ports."},
        {L"web_intro_2", L"Open this page from a client PC, download the installer BAT, and run it with administrator rights when needed."},
        {L"web_intro_server_prefix", L"This server is currently using"},
        {L"web_intro_server_suffix", L"to provide printer installation settings."},
        {L"web_intro_download", L"Please download the matching setup file for each printer port below and run it on the client PC."},
        {L"web_intro_folder", L"Keep the setup file and driver package in the same folder for faster installation."},
        {L"web_manual_prefix", L"If you need manual TCP/IP setup, choose either:"},
        {L"web_manual_or", L"or"},
        {L"web_manual_recommend", L"(Recommended: use the host name so printing keeps working if the IP address changes.)"},
        {L"web_access_url", L"Web access"},
        {L"web_server_host", L"Server host"},
        {L"web_rename_pending", L"Note: the computer name was changed, but it only takes effect after restarting this server. Clients can connect by the new name once the server has been restarted; installer scripts downloaded before the restart still use the old name."},
        {L"web_host_name", L"Host name"},
        {L"web_available_count", L"Available printer count"},
        {L"web_printer_badge", L"Printer %d"},
        {L"web_driver", L"Driver"},
        {L"web_raw_port", L"RAW port"},
        {L"web_host", L"Host"},
        {L"web_download_setup", L"Download setup file"},
        {L"web_download_driver", L"Download driver package"},
        {L"web_batch_heading", L"Batch install"},
        {L"web_batch_hint", L"Tick the printers to install (or use Select all), then download one setup BAT and one driver package - running the BAT installs every selected printer at once. Both files must stay in the same folder. Note: your browser may block downloads - click \"Keep\" to continue."},
        {L"web_select_all", L"Select all"},
        {L"web_batch_selected", L"Selected: {0}"},
        {L"web_batch_download_setup", L"Download batch setup BAT"},
        {L"web_batch_download_driver", L"Download batch driver package"},
        {L"installer_multi_title", L"Batch setup finished"},
        {L"installer_multi_body", L"{0} printer(s) installed successfully; {1} failed."},
        {L"installer_multi_fail", L" Failed printers: "},
        {L"web_capt_note", L"CAPT-class printer (e.g. Canon LBP2900): the vendor driver rejects TCP/IP ports on clients, so the package carries configuration only. The setup script installs the built-in Microsoft PS Class Driver automatically, syncs the server's paper forms and standard print defaults (paper size, orientation, copies...); vendor-private Canon options stay effective on the server side, where the final output is produced."},
        {L"web_footer_note", L"Note: your browser may block downloads. Click \"Keep\" to continue."},
        {L"web_scan_link", L"Scan (network scanner)"},
        {L"web_scan_results_link", L"Scan results (scanner button)"},
        {L"log_scan_button_registered", L"Scan button registered: %s"},
        {L"log_scan_button_register_failed", L"Scan button registration failed: %s"},
        {L"button_check_update", L"Check for updates"},
        {L"update_checking_log", L"Checking for updates..."},
        {L"update_found_log", L"New version %s found."},
        {L"update_none_log", L"Already the latest version (%s)."},
        {L"update_check_failed", L"Update check failed: %s"},
        {L"update_available_prompt", L"Version %s is available (current version %s).\r\n\r\nDownload and install it now?\r\nThe application restarts automatically once the update is in place."},
        {L"update_downloading", L"Downloading update %s ..."},
        {L"update_download_failed", L"Update download failed: %s"},
        {L"update_restarting", L"Update ready. The application exits now; the updater swaps the EXE and restarts it automatically. A rollback copy is kept as *.old.exe."},
        {L"update_notes_log", L"Update notes for %s:"},
        {L"update_apply_failed", L"Failed to schedule the update: %s"},
        {L"web_empty_title", L"No printers configured"},
        {L"web_empty_body", L"Open the desktop app, add a printer entry, and start the server."},
        {L"web_api_heading", L"Print API"},
        {L"web_api_body", L"Send a document over HTTP and the server renders it through the printer driver. No printer driver is needed on the client."},
        {L"web_api_example", L"Example"},
        {L"web_api_list", L"Query parameters: printer, copies, paper, orientation, fit, scale, monochrome, fontsize, font"},
    };
}

StringMap BuildBaseTraditionalChineseStrings() {
    return {
        {L"app_title", L"PrtEasyServer - Windows 網路印表機伺服器"},
        {L"tab_server", L"伺服器管理"},
        {L"tab_test", L"測試工具"},
        {L"tab_settings", L"設定"},
        {L"frame_config", L"印表機設定"},
        {L"config_hint", L"可同時新增多組印表機設定，啟動後會一起監聽所有已填寫的連接埠。"},
        {L"label_installed_printer", L"已安裝印表機"},
        {L"label_raw_port", L"連接埠"},
        {L"label_web_port", L"網頁連接埠"},
        {L"web_port_hint", L"設為 80 時，其他電腦可直接輸入伺服器 IP 開啟設定頁面。"},
        {L"button_add", L"新增"},
        {L"button_add_group", L"新增一組"},
        {L"button_update", L"更新"},
        {L"button_update_group", L"更新這組"},
        {L"button_modify_group", L"修改所選項目"},
        {L"button_remove", L"刪除"},
        {L"button_remove_group", L"刪除一組"},
        {L"button_refresh_printers", L"重新整理印表機"},
        {L"button_save", L"儲存設定"},
        {L"button_start", L"啟動伺服器"},
        {L"button_stop", L"停止伺服器"},
        {L"button_open_web", L"開啟網頁"},
        {L"button_add_startup", L"加入"},
        {L"button_remove_startup", L"移除"},
        {L"column_printer", L"印表機"},
        {L"column_port", L"連接埠"},
        {L"frame_server_control", L"伺服器控制"},
        {L"frame_autostart", L"開機自動啟動"},
        {L"frame_server_logs", L"伺服器日誌"},
        {L"button_open_log_folder", L"開啟日誌資料夾"},
        {L"log_open_folder_failed", L"無法開啟日誌資料夾。"},
        {L"status_running", L"[OK] 伺服器運行中"},
        {L"status_stopped", L"[STOP] 伺服器已停止"},
        {L"startup_enabled", L"[OK] 已加入開機自動啟動"},
        {L"startup_disabled", L"[STOP] 未啟用開機自動啟動"},
        {L"status_web_url", L"網頁設定"},
        {L"status_ports", L"RAW 連接埠"},
        {L"status_printer_count", L"已設定印表機"},
        {L"frame_test_config", L"連線測試"},
        {L"label_test_port", L"測試連接埠"},
        {L"button_test_connection", L"測試連線"},
        {L"button_send_sample", L"送出測試頁"},
        {L"frame_test_logs", L"測試日誌"},
        {L"test_intro", L"測試工具固定連到 localhost，用來驗證某個 RAW 監聽埠是否可用。"},
        {L"frame_app_settings", L"應用程式設定"},
        {L"setting_minimize_to_tray", L"關閉視窗時縮小到系統匣"},
        {L"setting_enable_lpd", L"啟用 LPD 監聽（RFC 1179），供傳統用戶端連線"},
        {L"label_lpd_port", L"LPD 連接埠"},
        {L"setting_enable_mdns", L"透過 mDNS（Bonjour）探索廣播印表機"},
        {L"setting_enable_update_check", L"啟動時自動檢查更新"},
        {L"log_update_check_disabled", L"自動更新檢查已關閉（可在設定中開啟）。"},
        {L"frame_language", L"語系"},
        {L"label_language", L"介面語言"},
        {L"button_apply_language", L"套用語言"},
        {L"language_option_zh_cn", L"簡體中文"},
        {L"language_option_tw", L"繁體中文"},
        {L"language_option_en", L"English"},
        {L"frame_about", L"關於"},
        {L"about_text", L"PrtEasyServer - Windows 網路印表機伺服器\r\n版本 2.4.2.1\r\n\r\nC++ x64 版本，支援 Windows 7 / 10 / 11。\r\n提供 RAW 9100 列印分享與內建安裝設定網頁。"},
        {L"tray_show_window", L"顯示視窗"},
        {L"tray_hide_window", L"隱藏視窗"},
        {L"tray_quit", L"結束程式"},
        {L"message_select_printer", L"請先選擇已安裝的印表機。"},
        {L"message_invalid_raw_port", L"RAW 連接埠必須介於 1 到 65535 之間。"},
        {L"message_invalid_web_port", L"網頁連接埠必須介於 1 到 65535 之間。"},
        {L"message_duplicate_port", L"每台印表機都必須使用不同的 RAW 連接埠。"},
        {L"message_save_failed", L"儲存 config.json 失敗。"},
        {L"label_log_level", L"日誌詳細程度"},
        {L"log_level_concise", L"精簡（僅顯示結果）"},
        {L"log_level_normal", L"標準"},
        {L"log_level_verbose", L"詳細（全部內容）"},
        {L"message_start_server_first", L"請先啟動伺服器。"},
        {L"message_invalid_test_port", L"請輸入正確的測試連接埠。"},
        {L"message_language_save_failed", L"儲存語言設定失敗。"},
        {L"installer_success_title", L"安裝完成"},
        {L"installer_success_message", L"印表機佇列「__PRINTER_NAME__」已可使用。"},
        {L"installer_missing_title", L"找不到驅動程式"},
        {L"installer_missing_message", L"已建立印表機連接埠，但找不到對應的驅動程式。請手動完成新增印表機精靈。\n\n詳細過程已記錄到：__SETUP_LOG_PATH__"},
        {L"installer_queue_failed_title", L"請手動完成安裝"},
        {L"installer_queue_failed_message", L"已找到驅動程式套件，但無法自動建立印表機佇列。現在將開啟新增印表機視窗。"},
        {L"installer_error_extract_archive", L"無法解壓縮驅動程式壓縮檔。"},
        {L"installer_error_create_port", L"建立印表機連接埠失敗："},
        {L"installer_extract_script_failed", L"無法解開內嵌的 PowerShell 安裝腳本。"},
        {L"installer_batch_failed", L"安裝程式失敗。ErrorLevel=%ERR%"},
        {L"elevation_prompt_title", L"需要系統管理員權限"},
        {L"elevation_prompt_text", L"安裝印表機驅動程式和建立印表機連接埠需要系統管理員權限。\n是否以系統管理員身分重新啟動本程式？"},
        {L"installer_request_admin", L"正在請求系統管理員權限，請在彈出的確認視窗中點擊「是」..."},
        {L"installer_elevation_cancelled", L"未取得系統管理員權限，安裝已取消。"},
        {L"log_added_printer", L"已新增印表機設定: %s -> %d"},
        {L"log_updated_printer", L"已更新印表機設定: %s -> %d"},
        {L"log_removed_printer", L"已刪除印表機設定: %s"},
        {L"log_saved_config", L"已儲存設定檔: %s"},
        {L"log_start_done", L"已送出啟動伺服器要求。"},
        {L"log_start_failed", L"伺服器啟動失敗。"},
        {L"log_stop_done", L"已送出停止伺服器要求。"},
        {L"log_restarting_for_config", L"設定已更新，正在重新啟動伺服器..."},
        {L"log_restart_done", L"伺服器已使用新設定重新啟動。"},
        {L"log_restart_failed", L"伺服器重新啟動失敗，目前處於停止狀態。請檢查連接埠與設定。"},
        {L"message_restart_failed", L"儲存後重新啟動伺服器失敗，伺服器目前已停止，請檢查連接埠與設定。"},
        {L"log_testing", L"正在測試 localhost:%d ..."},
        {L"log_test_ok", L"[測試成功] %s"},
        {L"log_test_fail", L"[測試失敗] %s"},
        {L"log_language_restart", L"語言已套用，正在重新啟動程式..."},
        {L"log_auto_starting", L"已找到印表機設定，正在自動啟動伺服器..."},
        {L"log_no_printers_for_autostart", L"目前沒有有效的印表機設定，已略過自動啟動。"},
        {L"log_hidden_to_tray", L"視窗已縮到系統匣。"},
        {L"log_startup_added", L"已加入 Windows 開機自動啟動。"},
        {L"log_startup_removed", L"已自 Windows 開機自動啟動移除。"},
        {L"log_startup_add_failed", L"加入 Windows 開機自動啟動失敗: %s"},
        {L"log_startup_remove_failed", L"移除 Windows 開機自動啟動失敗: %s"},
        {L"web_title", L"PrtEasyServer 印表機設定"},
        {L"web_eyebrow", L"PRTEASYSERVER SERVICE"},
        {L"web_heading", L"Windows 網路印表機伺服器"},
        {L"web_intro_1", L"這台 Windows 電腦目前透過 RAW 9100 TCP/IP 連接埠分享本機印表機。"},
        {L"web_intro_2", L"請在其他電腦開啟這個頁面，下載安裝 BAT，必要時以系統管理員身分執行。"},
        {L"web_intro_server_prefix", L"這台伺服器目前使用"},
        {L"web_intro_server_suffix", L"提供印表機安裝設定。"},
        {L"web_intro_download", L"請依照下方每台印表機的連接埠下載對應安裝檔，並在客戶端執行。"},
        {L"web_intro_folder", L"設定檔及驅動程式建議放在同個目錄以便快速安裝。"},
        {L"web_manual_prefix", L"如需手動 TCP/IP 設置請擇一選擇:"},
        {L"web_manual_or", L"或"},
        {L"web_manual_recommend", L"（建議使用 主機名稱 來設置，避免 IP 變動時無法連接）"},
        {L"web_access_url", L"網頁入口"},
        {L"web_server_host", L"伺服器主機"},
        {L"web_rename_pending", L"注意：電腦名稱已變更，需重新啟動這台伺服器電腦後才會生效。重啟後用戶端即可使用新名稱連接；重啟前下載的安裝腳本仍使用舊名稱。"},
        {L"web_host_name", L"主機名稱"},
        {L"web_available_count", L"可安裝印表機數量"},
        {L"web_printer_badge", L"印表機%d"},
        {L"web_driver", L"驅動"},
        {L"web_raw_port", L"RAW 連接埠"},
        {L"web_host", L"主機"},
        {L"web_download_setup", L"下載設定檔"},
        {L"web_download_driver", L"下載驅動程式"},
        {L"web_batch_heading", L"批次安裝"},
        {L"web_batch_hint", L"勾選要安裝的印表機（或使用全選），下載一份安裝 BAT 與一份驅動程式封裝，執行 BAT 即可一次安裝所有勾選的印表機。兩個檔案必須放在同一個資料夾。下載檔案可能會被瀏覽器阻擋，可點「保留」繼續完成下載。"},
        {L"web_select_all", L"全選"},
        {L"web_batch_selected", L"已選 {0} 台"},
        {L"web_batch_download_setup", L"下載批次安裝 BAT"},
        {L"web_batch_download_driver", L"下載批次驅動程式封裝"},
        {L"installer_multi_title", L"批次安裝完成"},
        {L"installer_multi_body", L"已成功安裝 {0} 台印表機；{1} 台失敗。"},
        {L"installer_multi_fail", L"失敗印表機："},
        {L"web_capt_note", L"CAPT 類印表機（如佳能 LBP2900）：原廠驅動不支援用戶端的 TCP/IP 連接埠，故安裝包僅攜帶配置資訊。安裝腳本會自動改用系統內建的 Microsoft PS Class Driver，並同步伺服器的紙型與標準列印預設值（紙張、方向、份數等）；佳能私有進階選項在伺服器端生效，由伺服器完成最終輸出。"},
        {L"web_footer_note", L"注意：下載檔案可能會被瀏覽器阻擋，可點「保留」繼續完成下載。"},
        {L"web_scan_link", L"掃描（網路掃描器）"},
        {L"web_scan_results_link", L"掃描記錄（掃描器按鍵）"},
        {L"log_scan_button_registered", L"掃描按鍵已註冊：%s"},
        {L"log_scan_button_register_failed", L"掃描按鍵註冊失敗：%s"},
        {L"button_check_update", L"檢查更新"},
        {L"update_checking_log", L"正在檢查更新..."},
        {L"update_found_log", L"發現新版本 %s。"},
        {L"update_none_log", L"已是最新版本（%s）。"},
        {L"update_check_failed", L"檢查更新失敗：%s"},
        {L"update_available_prompt", L"有新版本 %s 可用（目前版本 %s）。\r\n\r\n要立即下載並安裝嗎？\r\n更新完成後程式會自動重啟。"},
        {L"update_downloading", L"正在下載更新 %s ..."},
        {L"update_download_failed", L"下載更新失敗：%s"},
        {L"update_restarting", L"更新包已就緒。程式即將退出，更新器會自動替換 EXE 並重啟；舊版已備份為 *.old.exe。"},
        {L"update_notes_log", L"本次更新內容（%s）："},
        {L"update_apply_failed", L"安排更新失敗：%s"},
        {L"web_empty_title", L"目前沒有印表機設定"},
        {L"web_empty_body", L"請先在桌面程式新增印表機設定並啟動伺服器。"},
        {L"web_api_heading", L"列印 API"},
        {L"web_api_body", L"透過 HTTP 傳送文件，由伺服器使用印表機驅動程式轉譯後列印，用戶端不需要安裝印表機驅動程式。"},
        {L"web_api_example", L"範例"},
        {L"web_api_list", L"查詢參數：printer、copies、paper、orientation、fit、scale、monochrome、fontsize、font"},
    };
}

StringMap BuildBaseSimplifiedChineseStrings() {
    return {
        {L"app_title", L"PrtEasyServer - Windows 网络打印机服务器"},
        {L"tab_server", L"服务器管理"},
        {L"tab_test", L"测试工具"},
        {L"tab_settings", L"设置"},
        {L"frame_config", L"打印机设置"},
        {L"config_hint", L"可同时新增多组打印机设置，启动后会一起监听所有已填写的端口。"},
        {L"label_installed_printer", L"已安装打印机"},
        {L"label_raw_port", L"端口"},
        {L"label_web_port", L"网页端口"},
        {L"web_port_hint", L"设置为 80 时，其他电脑可直接输入服务器 IP 打开设置页面。"},
        {L"button_add", L"新增"},
        {L"button_add_group", L"新增一项"},
        {L"button_update", L"更新"},
        {L"button_update_group", L"更新这组"},
        {L"button_modify_group", L"修改所选项"},
        {L"button_remove", L"删除"},
        {L"button_remove_group", L"删除一组"},
        {L"button_refresh_printers", L"刷新打印机"},
        {L"button_save", L"保存设置"},
        {L"button_start", L"启动服务器"},
        {L"button_stop", L"停止服务器"},
        {L"button_open_web", L"打开网页"},
        {L"button_add_startup", L"加入"},
        {L"button_remove_startup", L"移除"},
        {L"column_printer", L"打印机"},
        {L"column_port", L"端口"},
        {L"frame_server_control", L"服务器控制"},
        {L"frame_autostart", L"开机自动启动"},
        {L"frame_server_logs", L"服务器日志"},
        {L"button_open_log_folder", L"打开日志文件夹"},
        {L"log_open_folder_failed", L"无法打开日志文件夹。"},
        {L"status_running", L"[OK] 服务器运行中"},
        {L"status_stopped", L"[STOP] 服务器已停止"},
        {L"startup_enabled", L"[OK] 已加入开机自动启动"},
        {L"startup_disabled", L"[STOP] 未启用开机自动启动"},
        {L"status_web_url", L"网页设置"},
        {L"status_ports", L"RAW 端口"},
        {L"status_printer_count", L"已设置打印机"},
        {L"frame_test_config", L"连接测试"},
        {L"label_test_port", L"测试端口"},
        {L"button_test_connection", L"测试连接"},
        {L"button_send_sample", L"送出测试页"},
        {L"frame_test_logs", L"测试日志"},
        {L"test_intro", L"测试工具固定连到 localhost，用来验证某个 RAW 监听埠是否可用。"},
        {L"frame_app_settings", L"应用程式设置"},
        {L"setting_minimize_to_tray", L"关闭视窗时缩小到系统匣"},
        {L"setting_enable_lpd", L"启用 LPD 监听（RFC 1179），供传统客户端连接"},
        {L"label_lpd_port", L"LPD 端口"},
        {L"setting_enable_mdns", L"通过 mDNS（Bonjour）探索广播打印机"},
        {L"setting_enable_update_check", L"启动时自动检查更新"},
        {L"log_update_check_disabled", L"自动更新检查已关闭（可在设置中开启）。"},
        {L"frame_language", L"语言"},
        {L"label_language", L"界面语言"},
        {L"button_apply_language", L"应用语言"},
        {L"language_option_zh_cn", L"简体中文"},
        {L"language_option_tw", L"繁体中文"},
        {L"language_option_en", L"English"},
        {L"frame_about", L"关于"},
        {L"about_text", L"PrtEasyServer - Windows 网络打印机服务器\n版本 2.4.2.1\n\nC++ x64 版本，支援 Windows 7 / 10 / 11。\n提供 RAW 9100 打印分享与内建安装设置网页。"},
        {L"tray_show_window", L"显示视窗"},
        {L"tray_hide_window", L"隐藏视窗"},
        {L"tray_quit", L"结束程式"},
        {L"message_select_printer", L"请先选择已安装的打印机。"},
        {L"message_invalid_raw_port", L"RAW 端口必须介于 1 到 65535 之间。"},
        {L"message_invalid_web_port", L"网页端口必须介于 1 到 65535 之间。"},
        {L"message_duplicate_port", L"每台打印机都必须使用不同的 RAW 端口。"},
        {L"message_save_failed", L"保存 config.json 失败。"},
        {L"label_log_level", L"日志详细程度"},
        {L"log_level_concise", L"简洁（仅显示结果）"},
        {L"log_level_normal", L"标准"},
        {L"log_level_verbose", L"详细（全部内容）"},
        {L"message_start_server_first", L"请先启动服务器。"},
        {L"message_invalid_test_port", L"请输入正确的测试端口。"},
        {L"message_language_save_failed", L"保存语言设置失败。"},
        {L"installer_success_title", L"安装完成"},
        {L"installer_success_message", L"打印机伫列「__PRINTER_NAME__」已可使用。"},
        {L"installer_missing_title", L"找不到驱动程序"},
        {L"installer_missing_message", L"已建立打印机端口，但找不到对应的驱动程序。请手动完成新增打印机精灵。\n\n详细过程已记录到：__SETUP_LOG_PATH__"},
        {L"installer_queue_failed_title", L"请手动完成安装"},
        {L"installer_queue_failed_message", L"已找到驱动程序套件，但无法自动建立打印机伫列。现在将打开新增打印机视窗。"},
        {L"installer_error_extract_archive", L"无法解压缩驱动程序压缩档。"},
        {L"installer_error_create_port", L"建立打印机端口失败："},
        {L"installer_extract_script_failed", L"无法解开内嵌的 PowerShell 安装脚本。"},
        {L"installer_batch_failed", L"安装程式失败。ErrorLevel=%ERR%"},
        {L"elevation_prompt_title", L"需要管理员权限"},
        {L"elevation_prompt_text", L"安装打印机驱动和创建打印机端口需要管理员权限。\n是否以管理员身份重新启动本程序？"},
        {L"installer_request_admin", L"正在请求系统管理员权限，请在弹出的确认窗口中点击“是”..."},
        {L"installer_elevation_cancelled", L"未取得系统管理员权限，安装已取消。"},
        {L"log_added_printer", L"已新增打印机设置: %s -> %d"},
        {L"log_updated_printer", L"已更新打印机设置: %s -> %d"},
        {L"log_removed_printer", L"已删除打印机设置: %s"},
        {L"log_saved_config", L"已保存设置档: %s"},
        {L"log_start_done", L"已送出启动服务器要求。"},
        {L"log_start_failed", L"服务器启动失败。"},
        {L"log_stop_done", L"已送出停止服务器要求。"},
        {L"log_restarting_for_config", L"设置已更新，正在重新启动服务器..."},
        {L"log_restart_done", L"服务器已使用新设置重新启动。"},
        {L"log_restart_failed", L"服务器重新启动失败，目前处于停止状态。请检查端口与设置。"},
        {L"message_restart_failed", L"保存后重新启动服务器失败，服务器目前已停止，请检查端口与设置。"},
        {L"log_testing", L"正在测试 localhost:%d ..."},
        {L"log_test_ok", L"[测试成功] %s"},
        {L"log_test_fail", L"[测试失败] %s"},
        {L"log_language_restart", L"语言已套用，正在重新启动程式..."},
        {L"log_auto_starting", L"已找到打印机设置，正在自动启动服务器..."},
        {L"log_no_printers_for_autostart", L"目前没有有效的打印机设置，已略过自动启动。"},
        {L"log_hidden_to_tray", L"视窗已缩到系统匣。"},
        {L"log_startup_added", L"已加入 Windows 开机自动启动。"},
        {L"log_startup_removed", L"已自 Windows 开机自动启动移除。"},
        {L"log_startup_add_failed", L"加入 Windows 开机自动启动失败: %s"},
        {L"log_startup_remove_failed", L"移除 Windows 开机自动启动失败: %s"},
        {L"web_title", L"PrtEasyServer 打印机设置"},
        {L"web_eyebrow", L"PRTEASYSERVER SERVICE"},
        {L"web_heading", L"Windows 网络打印机服务器"},
        {L"web_intro_1", L"这台 Windows 电脑目前透过 RAW 9100 TCP/IP 端口分享本机打印机。"},
        {L"web_intro_2", L"请在其他电脑打开这个页面，下载安装 BAT，必要时以系统管理员身分执行。"},
        {L"web_intro_server_prefix", L"这台服务器目前使用"},
        {L"web_intro_server_suffix", L"提供打印机安装设置。"},
        {L"web_intro_download", L"请依照下方每台打印机的端口下载对应安装档，并在客户端执行。"},
        {L"web_intro_folder", L"设置档及驱动程序建议放在同一目录以便快速安装。"},
        {L"web_manual_prefix", L"如需手动 TCP/IP 设置请择一选择:"},
        {L"web_manual_or", L"或"},
        {L"web_manual_recommend", L"（建议使用 主机名称 来设置，避免 IP 变动时无法连接）"},
        {L"web_access_url", L"网页入口"},
        {L"web_server_host", L"服务器主机"},
        {L"web_rename_pending", L"注意：计算机名已修改，需重启这台服务器电脑后才会生效。重启后客户端即可使用新名称连接；重启前下载的安装脚本仍使用旧名称。"},
        {L"web_host_name", L"主机名称"},
        {L"web_available_count", L"可用打印机数量"},
        {L"web_printer_badge", L"打印机%d"},
        {L"web_driver", L"驱动"},
        {L"web_raw_port", L"RAW 端口"},
        {L"web_host", L"主机"},
        {L"web_download_setup", L"下载设置档"},
        {L"web_download_driver", L"下载驱动程序"},
        {L"web_batch_heading", L"批量安装"},
        {L"web_batch_hint", L"勾选要安装的打印机（或使用全选），下载一份安装 BAT 与一份驱动程序封装，运行 BAT 即可一次安装所有勾选的打印机。两个文件必须放在同一个文件夹。下载文件可能会被浏览器阻挡，可点「保留」继续完成下载。"},
        {L"web_select_all", L"全选"},
        {L"web_batch_selected", L"已选 {0} 台"},
        {L"web_batch_download_setup", L"下载批量安装 BAT"},
        {L"web_batch_download_driver", L"下载批量驱动程序封装"},
        {L"installer_multi_title", L"批量安装完成"},
        {L"installer_multi_body", L"已成功安装 {0} 台打印机；{1} 台失败。"},
        {L"installer_multi_fail", L"失败打印机："},
        {L"web_capt_note", L"CAPT 类打印机（如佳能 LBP2900）：原厂驱动不支持客户端的 TCP/IP 端口，故安装包仅携带配置信息。安装脚本会自动改用系统内置的 Microsoft PS Class Driver，并同步服务器的纸型与标准打印默认值（纸张、方向、份数等）；佳能私有高级选项在服务器端生效，由服务器完成最终输出。"},
        {L"web_footer_note", L"注意：下载文件可能会被浏览器阻挡，可点「保留」继续完成下载。"},
        {L"web_scan_link", L"扫描（网络扫描器）"},
        {L"web_scan_results_link", L"扫描记录（扫描器按键）"},
        {L"log_scan_button_registered", L"扫描按键已注册：%s"},
        {L"log_scan_button_register_failed", L"扫描按键注册失败：%s"},
        {L"button_check_update", L"检查更新"},
        {L"update_checking_log", L"正在检查更新..."},
        {L"update_found_log", L"发现新版本 %s。"},
        {L"update_none_log", L"已是最新版本（%s）。"},
        {L"update_check_failed", L"检查更新失败：%s"},
        {L"update_available_prompt", L"有新版本 %s 可用（当前版本 %s）。\r\n\r\n要立即下载并安装吗？\r\n更新完成后程序会自动重启。"},
        {L"update_downloading", L"正在下载更新 %s ..."},
        {L"update_download_failed", L"下载更新失败：%s"},
        {L"update_restarting", L"更新包已就绪。程序即将退出，更新器会自动替换 EXE 并重启；旧版已备份为 *.old.exe。"},
        {L"update_notes_log", L"本次更新内容（%s）："},
        {L"update_apply_failed", L"安排更新失败：%s"},
        {L"web_empty_title", L"目前没有打印机设置"},
        {L"web_empty_body", L"请先在桌面程式新增打印机设置并启动服务器。"},
        {L"web_api_heading", L"打印 API"},
        {L"web_api_body", L"通过 HTTP 传送文档，由服务器使用打印机驱动程序转换后打印，客户端无需安装打印机驱动。"},
        {L"web_api_example", L"示例"},
        {L"web_api_list", L"查询参数：printer、copies、paper、orientation、fit、scale、monochrome、fontsize、font"},
    };
}

}  // namespace

LocalizationManager::LocalizationManager()
    : languageRoot_(JoinPath(GetModuleDirectory(), L"language")),
      currentLanguage_(L"en"),
      strings_(BuildDefaultEnglishStrings()),
      fallbackStrings_(BuildDefaultEnglishStrings()) {
}

bool LocalizationManager::Initialize(const std::wstring& requestedLanguage) {
    EnsureDefaultLanguageFiles();
    fallbackStrings_ = BuildDefaultEnglishStrings();
    const std::wstring requestedCode = NormalizeLanguageCode(requestedLanguage);

    if (requestedCode == L"zh-cn") {
        currentLanguage_ = L"zh-cn";
        strings_ = BuildDefaultSimplifiedChineseStrings();
        LoadBundle(currentLanguage_, &strings_);
        return true;
    }

    if (requestedCode == L"tw") {
        currentLanguage_ = L"tw";
        strings_ = BuildDefaultTraditionalChineseStrings();
        LoadBundle(currentLanguage_, &strings_);
        return true;
    }

    if (requestedCode == L"en") {
        currentLanguage_ = L"en";
        strings_ = BuildDefaultEnglishStrings();
        LoadBundle(currentLanguage_, &strings_);
        return true;
    }

    StringMap customBundle = BuildDefaultEnglishStrings();
    if (LoadBundle(requestedCode, &customBundle)) {
        currentLanguage_ = requestedCode;
        strings_ = std::move(customBundle);
        return true;
    }

    currentLanguage_ = L"en";
    strings_ = BuildDefaultEnglishStrings();
    LoadBundle(currentLanguage_, &strings_);
    return true;
}

std::wstring LocalizationManager::Get(const std::wstring& key) const {
    const auto it = strings_.find(key);
    if (it != strings_.end()) {
        return it->second;
    }
    const auto fallback = fallbackStrings_.find(key);
    if (fallback != fallbackStrings_.end()) {
        return fallback->second;
    }
    return key;
}

std::wstring LocalizationManager::GetLanguageFilePath(const std::wstring& code) const {
    return JoinPath(languageRoot_, NormalizeLanguageCode(code) + L".txt");
}

const std::wstring& LocalizationManager::GetCurrentLanguage() const {
    return currentLanguage_;
}

std::vector<std::wstring> LocalizationManager::GetAvailableLanguages() const {
    EnsureDefaultLanguageFiles();

    std::vector<std::wstring> languages = GetSupportedLanguages();
    const std::wstring pattern = JoinPath(languageRoot_, L"*.txt");

    WIN32_FIND_DATAW data{};
    HANDLE findHandle = ::FindFirstFileW(pattern.c_str(), &data);
    if (findHandle == INVALID_HANDLE_VALUE) {
        return languages;
    }

    do {
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            continue;
        }

        std::wstring fileName = data.cFileName;
        const std::size_t dot = fileName.find_last_of(L'.');
        if (dot == std::wstring::npos) {
            continue;
        }

        fileName = fileName.substr(0, dot);
        const std::wstring code = NormalizeLanguageCode(fileName);
        if (code.empty()) {
            continue;
        }
        if (std::find(languages.begin(), languages.end(), code) == languages.end()) {
            languages.push_back(code);
        }
    } while (::FindNextFileW(findHandle, &data));

    ::FindClose(findHandle);

    if (languages.size() > 2) {
        std::sort(languages.begin() + 2, languages.end());
    }

    return languages;
}

std::wstring LocalizationManager::NormalizeLanguageCode(const std::wstring& value) {
    std::wstring normalized = ToLowerCopy(Trim(ReplaceAll(value, L"_", L"-")));
    std::wstring safe;
    safe.reserve(normalized.size());
    for (wchar_t ch : normalized) {
        if ((ch >= L'a' && ch <= L'z') || (ch >= L'0' && ch <= L'9') || ch == L'-') {
            safe.push_back(ch);
        }
    }
    normalized = safe;
    if (normalized.empty()) {
        // Keep empty input empty: callers rely on an empty result to trigger
        // auto-detection (ConfigStore::Load) or to skip unknown entries.
        // Returning "en" here silently overrode the "language": "" template
        // and disabled first-run locale detection.
        return normalized;
    }
    if (normalized == L"zh-cn" || normalized == L"zh-sg" || normalized == L"zh-hans" || normalized == L"zh-hans-cn" || normalized == L"zh-hans-sg") {
        return L"zh-cn";
    }
    if (normalized == L"tw" || normalized == L"zh-tw" || normalized == L"zh-hk" || normalized == L"zh-mo" || normalized == L"zh-hant") {
        return L"tw";
    }
    if (normalized.find(L"zh-") == 0 && normalized.find(L"hant") != std::wstring::npos) {
        return L"tw";
    }
    if (normalized == L"en" || normalized == L"en-us" || normalized == L"en-gb") {
        return L"en";
    }
    return normalized;
}

std::wstring LocalizationManager::DetectDefaultLanguage() {
    wchar_t localeName[LOCALE_NAME_MAX_LENGTH] = {};
    if (::GetUserDefaultLocaleName(localeName, LOCALE_NAME_MAX_LENGTH) > 0) {
        const std::wstring normalizedLocale = NormalizeLanguageCode(localeName);
        if (normalizedLocale == L"tw") return L"tw";
        if (normalizedLocale == L"zh-cn") return L"zh-cn";
    }

    const LANGID languageId = ::GetUserDefaultUILanguage();
    switch (PRIMARYLANGID(languageId)) {
        case LANG_CHINESE:
            switch (SUBLANGID(languageId)) {
                case SUBLANG_CHINESE_SIMPLIFIED:
                case SUBLANG_CHINESE_SINGAPORE:
                    return L"zh-cn";
                case SUBLANG_CHINESE_TRADITIONAL:
                case SUBLANG_CHINESE_HONGKONG:
                case SUBLANG_CHINESE_MACAU:
                    return L"tw";
                default:
                    break;
            }
            break;
        default:
            break;
    }

    // User request: default to Simplified Chinese for unrecognised locales
    // (only Traditional-Chinese locales pick "tw"; everything else zh-cn).
    return L"zh-cn";
}

std::vector<std::wstring> LocalizationManager::GetSupportedLanguages() {
    return {L"zh-cn", L"tw", L"en"};
}

void LocalizationManager::EnsureDefaultLanguageFiles() const {
    EnsureDirectory(languageRoot_);

    for (const std::wstring& code : GetSupportedLanguages()) {
        const std::wstring path = GetLanguageFilePath(code);
        StringMap merged = GetBuiltInBundle(code);
        if (FileExists(path)) {
            LoadBundle(code, &merged);
        }
        WriteUtf8File(path, WideToUtf8(SerializeLanguageFile(merged)), true);
    }

    const std::wstring pattern = JoinPath(languageRoot_, L"*.txt");
    WIN32_FIND_DATAW data{};
    HANDLE findHandle = ::FindFirstFileW(pattern.c_str(), &data);
    if (findHandle == INVALID_HANDLE_VALUE) {
        return;
    }

    do {
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            continue;
        }

        const std::wstring path = JoinPath(languageRoot_, data.cFileName);
        const std::wstring raw = ReadUtf8File(path);
        if (raw.find(L"\n") != std::wstring::npos && raw.find(L"\r\n") == std::wstring::npos) {
            const std::wstring normalized = ReplaceAll(raw, L"\n", L"\r\n");
            WriteUtf8File(path, WideToUtf8(normalized), true);
        }
    } while (::FindNextFileW(findHandle, &data));

    ::FindClose(findHandle);
}

bool LocalizationManager::LoadBundle(const std::wstring& code, StringMap* target) const {
    if (target == nullptr) {
        return false;
    }

    const std::wstring path = GetLanguageFilePath(code);
    if (!FileExists(path)) {
        return false;
    }

    std::wstringstream stream(ReadUtf8File(path));
    std::wstring line;
    std::size_t applied = 0;
    while (std::getline(stream, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == L'#' || line[0] == L';') {
            continue;
        }
        const std::size_t eq = line.find(L'=');
        if (eq == std::wstring::npos) {
            continue;
        }
        const std::wstring key = Trim(line.substr(0, eq));
        const std::wstring value = UnescapeFileValue(line.substr(eq + 1));
        if (!key.empty()) {
            (*target)[key] = value;
            ++applied;
        }
    }
    return applied > 0;
}

LocalizationManager::StringMap LocalizationManager::BuildDefaultEnglishStrings() {
    return BuildBaseEnglishStrings();
}

LocalizationManager::StringMap LocalizationManager::BuildDefaultTraditionalChineseStrings() {
    return BuildBaseTraditionalChineseStrings();
}

LocalizationManager::StringMap LocalizationManager::BuildDefaultSimplifiedChineseStrings() {
    return BuildBaseSimplifiedChineseStrings();
}

std::wstring LocalizationManager::SerializeLanguageFile(const StringMap& bundle) {
    std::wostringstream output;
    output << L"# PrtEasyServer language file\r\n";
    output << L"# Edit the values after '=' and restart the app.\r\n\r\n";
    for (const auto& entry : bundle) {
        output << entry.first << L"=" << EscapeFileValue(entry.second) << L"\r\n";
    }
    return output.str();
}

std::wstring LocalizationManager::EscapeFileValue(const std::wstring& value) {
    std::wstring output = value;
    output = ReplaceAll(output, L"\\", L"\\\\");
    output = ReplaceAll(output, L"\r", L"\\r");
    output = ReplaceAll(output, L"\n", L"\\n");
    output = ReplaceAll(output, L"\t", L"\\t");
    return output;
}

std::wstring LocalizationManager::UnescapeFileValue(const std::wstring& value) {
    std::wstring output = value;
    output = ReplaceAll(output, L"\\r", L"\r");
    output = ReplaceAll(output, L"\\n", L"\n");
    output = ReplaceAll(output, L"\\t", L"\t");
    output = ReplaceAll(output, L"\\\\", L"\\");
    return output;
}

const LocalizationManager::StringMap& LocalizationManager::GetBuiltInBundle(const std::wstring& code) {
    static const StringMap english = BuildDefaultEnglishStrings();
    static const StringMap traditionalChinese = BuildDefaultTraditionalChineseStrings();
    static const StringMap simplifiedChinese = BuildDefaultSimplifiedChineseStrings();
    const std::wstring normalized = NormalizeLanguageCode(code);
    if (normalized == L"tw") return traditionalChinese;
    if (normalized == L"zh-cn") return simplifiedChinese;
    return english;
}
