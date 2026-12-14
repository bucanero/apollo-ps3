#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <dirent.h>
#include <net/netctl.h>
#include <sysutil/sysutil.h>
#include <mbedtls/md5.h>
#include <mini18n.h>
#include <dbglogger_web.h>

#include "saves.h"
#include "menu.h"
#include "common.h"
#include "util.h"
#include "pfd.h"
#include "sfo.h"
#include "ps1card.h"
#include "mcio.h"
#include "dccard.h"
#include "svpng.h"
#include "lan_host.h"

static char host_buf[256];

static void _set_dest_path(char* path, int dest, const char* folder)
{
	switch (dest)
	{
	case STORAGE_USB0:
	case STORAGE_USB1:
	case STORAGE_USB2:
	case STORAGE_USB3:
	case STORAGE_USB4:
	case STORAGE_USB5:
	case STORAGE_USB6:
		sprintf(path, USB_PATH "%s", dest, folder);
		break;

	case STORAGE_HDD:
		sprintf(path, "%s%s", FAKE_USB_PATH, folder);
		break;

	default:
		path[0] = 0;
	}
}

static void downloadSave(const save_entry_t* entry, const char* file, int dst)
{
	char path[256];
	const char* folder = (entry->flags & SAVE_FLAG_PS3) ? PS3_SAVES_PATH_USB :
		(entry->flags & SAVE_FLAG_DC) ? DC_IMP_PATH_USB : PSV_SAVES_PATH_USB;

	_set_dest_path(path, dst, folder);
	if (mkdirs(path) != SUCCESS)
	{
		show_message("%s\n%s", _("Error! Export folder is not available:"), path);
		return;
	}

	if (!http_download(entry->path, file, APOLLO_LOCAL_CACHE "tmpsave.zip", 1))
	{
		char url[256];

		show_message("%s\n%s%s", _("Error downloading save game from:"), url_to_display(entry->path, url, sizeof(url)), file);
		return;
	}

	if (dst == STORAGE_HDD && (entry->flags & SAVE_FLAG_PS3) && apollo_config.online_opt)
	{
		char dirname[0x30];
		sfo_context_t* sfo = sfo_alloc();

		if (!extract_sfo(APOLLO_LOCAL_CACHE "tmpsave.zip", APOLLO_TMP_PATH) ||
			sfo_read(sfo, APOLLO_TMP_PATH "PARAM.SFO") < 0)
		{
			LOG("Unable to read from '%s'", APOLLO_TMP_PATH);
			sfo_free(sfo);

			show_message(_("Error extracting save game!"));
			return;
		}

		strncpy(dirname, (char*) sfo_get_param_value(sfo, "SAVEDATA_DIRECTORY"), sizeof(dirname));
		sfo_free(sfo);

		snprintf(path, sizeof(path), SAVES_PATH_HDD "%s/", apollo_config.user_id, dirname);
		if (dir_exists(path) == SUCCESS)
		{
			if (!show_dialog(DIALOG_TYPE_YESNO, "%s\n%s\n\n%s", _("Save game already exists in:"), path, _("Overwrite?")))
				return;
		}
		else if (!create_savegame_folder(dirname, APOLLO_TMP_PATH))
		{
			show_message(_("Error creating save game folder!"));
			return;
		}

		snprintf(path, sizeof(path), SAVES_PATH_HDD, apollo_config.user_id);
	}

	if (extract_zip(APOLLO_LOCAL_CACHE "tmpsave.zip", path))
		show_message("%s\n%s", _("Save game successfully downloaded to:"), path);
	else
		show_message(_("Error extracting save game!"));

	unlink_secure(APOLLO_LOCAL_CACHE "tmpsave.zip");
}

static uint32_t get_filename_id(const char* dir, const char* title_id)
{
	char path[128];
	uint32_t tid = 0;

	do
	{
		tid++;
		snprintf(path, sizeof(path), "%s%s-%08d.zip", dir, title_id, tid);
	}
	while (file_exists(path) == SUCCESS);

	return tid;
}

static void zipSave(const save_entry_t* entry, int dest)
{
	char exp_path[256];
	char export_file[256];
	char* tmp;
	uint32_t fid;
	int ret;

	_set_dest_path(exp_path, dest, PS3_EXPORT_PATH);
	if (mkdirs(exp_path) != SUCCESS)
	{
		show_message("%s\n%s", _("Error! Export folder is not available:"), exp_path);
		return;
	}

	init_loading_screen("Exporting save game...");

	fid = get_filename_id(exp_path, entry->title_id);
	snprintf(export_file, sizeof(export_file), "%s%s-%08d.zip", exp_path, entry->title_id, fid);

	asprintf(&tmp, entry->path);
	*strrchr(tmp, '/') = 0;
	*strrchr(tmp, '/') = 0;

	ret = zip_directory(tmp, entry->path, export_file);
	free(tmp);

	if (ret)
	{
		snprintf(export_file, sizeof(export_file), "%s%08d.txt", exp_path, apollo_config.user_id);
		FILE* f = fopen(export_file, "a");
		if (f)
		{
			fprintf(f, "%s-%08d.zip=%s\n", entry->title_id, fid, entry->name);
			fclose(f);
			file_chmod(export_file);
		}

		snprintf(export_file, sizeof(export_file), "%s" OWNER_XML_FILE, exp_path);
		save_xml_owner(export_file);
	}

	stop_loading_screen();
	if (!ret)
	{
		show_message("%s\n%s", _("Error! Can't export save game to:"), exp_path);
		return;
	}

	show_message("%s\n%s%s-%08d.zip", _("Zip file successfully saved to:"), exp_path, entry->title_id, fid);
}

static int _copy_save_usb(const save_entry_t* save, const char* exp_path)
{
	char copy_path[256];

	snprintf(copy_path, sizeof(copy_path), "%s%s/", exp_path, save->dir_name);
	LOG("Copying <%s> to %s...", save->path, copy_path);

	return (copy_directory(save->path, save->path, copy_path) == SUCCESS);
}

static void copySave(const save_entry_t* save, int dst, const char* path)
{
	char exp_path[256];

	_set_dest_path(exp_path, dst, path);
	if (strncmp(save->path, exp_path, strlen(exp_path)) == 0)
		return;

	if (mkdirs(exp_path) != SUCCESS)
	{
		show_message("%s\n%s", _("Error! Export folder is not available:"), exp_path);
		return;
	}

	init_loading_screen("Copying files...");
	_copy_save_usb(save, exp_path);
	stop_loading_screen();

	show_message("%s\n%s%s", _("Files successfully copied to:"), exp_path, save->dir_name);
}

static void copyAllSavesUSB(const save_entry_t* save, int dst, int all)
{
	char usb_path[256];
	int done = 0, err_count = 0;
	list_node_t *node;
	save_entry_t *item;
	uint64_t progress = 0;
	list_t *list = ((void**)save->dir_name)[0];

	_set_dest_path(usb_path, dst, PS3_SAVES_PATH_USB);
	if (mkdirs(usb_path) != SUCCESS)
	{
		show_message("%s\n%s", _("Error! Export folder is not available:"), usb_path);
		return;
	}

	init_progress_bar(_("Copying all saves..."), save->path);
	LOG("Copying all saves from '%s' to USB '%s'...", save->path, usb_path);

	for (node = list_head(list); (item = list_get(node)); node = list_next(node))
	{
		progress++;
		update_progress_bar(progress, list_count(list), item->name);
		if (item->type != FILE_TYPE_MENU && (item->flags & SAVE_FLAG_PS3) && (all || item->flags & SAVE_FLAG_SELECTED))
			(_copy_save_usb(item, usb_path) ? done++ : err_count++);
	}
	end_progress_bar();

	show_message("%d/%d %s", done, done+err_count, _("Saves copied to USB"));
}

static int _copy_save_hdd(const save_entry_t *item)
{
	char copy_path[256];

	snprintf(copy_path, sizeof(copy_path), SAVES_PATH_HDD "%s/", apollo_config.user_id, item->dir_name);

	if (dir_exists(copy_path) == SUCCESS)
		LOG("Overwriting! Save-game folder already exists: %s", copy_path);

	if (!create_savegame_folder(item->dir_name, item->path))
	{
		LOG("Error! Can't create save folder: %s", item->dir_name);
		return 0;
	}

	LOG("Copying <%s> to %s...", item->path, copy_path);
	return (copy_directory(item->path, item->path, copy_path) == SUCCESS);
}

static void copySaveHDD(const save_entry_t* save)
{
	char hdd_path[256];

	snprintf(hdd_path, sizeof(hdd_path), SAVES_PATH_HDD "%s/", apollo_config.user_id, save->dir_name);
	if (dir_exists(hdd_path) == SUCCESS &&
		!show_dialog(DIALOG_TYPE_YESNO, _("Save-game %s already exists! Overwrite?"), save->dir_name))
	{
		show_message(_("Error! Save-game %s already exists"), save->dir_name);
		return;
	}

	init_loading_screen("Copying save game...");
	int ret = _copy_save_hdd(save);
	stop_loading_screen();

	if (ret)
		show_message(_("Save-game %s copied to HDD"), save->dir_name);
	else
		show_message(_("Error! Failed to copy Save-game %s"), save->dir_name);
}

static int webReqHandler(web_request_t* req, web_response_t* out, void* list)
{
	list_node_t *node;
	save_entry_t *item;

	// http://ps3-ip:8080/
	if (strcmp(req->resource, "/") == 0)
	{
		uint64_t hash[2];
		mbedtls_md5_context ctx;

		mbedtls_md5_init(&ctx);
		mbedtls_md5_starts(&ctx);
		for (node = list_head(list); (item = list_get(node)); node = list_next(node))
			mbedtls_md5_update(&ctx, (uint8_t*) item->name, strlen(item->name));

		mbedtls_md5_finish(&ctx, (uint8_t*) hash);
		asprintf(&out->data, APOLLO_LOCAL_CACHE "web%016lx%016lx.html", hash[0], hash[1]);

		if (file_exists(out->data) == SUCCESS)
			return 1;

		FILE* f = fopen(out->data, "w");
		if (!f)
			return 0;

		fprintf(f, "<html><head><meta charset=\"UTF-8\"><style>h1, h2 { font-family: arial; } img { display: none; } table { border-collapse: collapse; margin: 25px 0; font-size: 0.9em; font-family: sans-serif; min-width: 400px; box-shadow: 0 0 20px rgba(0, 0, 0, 0.15); } table thead tr { background-color: #009879; color: #ffffff; text-align: left; } table th, td { padding: 12px 15px; } table tbody tr { border-bottom: 1px solid #dddddd; } table tbody tr:nth-of-type(even) { background-color: #f3f3f3; } table tbody tr:last-of-type { border-bottom: 2px solid #009879; }</style>");
		fprintf(f, "<script language=\"javascript\">function show(sid,src){var im=document.getElementById('img'+sid);im.src=src;im.style.display='block';document.getElementById('btn'+sid).style.display='none';}</script>");
		fprintf(f, "<title>Apollo Save Tool</title></head><body><h1>.:: Apollo Save Tool</h1><h2>Index of %s</h2><table><thead><tr><th>Name</th><th>Icon</th><th>Title ID</th><th>Folder</th><th>Location</th></tr></thead><tbody>", selected_entry->path);

		int i = 0;
		for (node = list_head(list); (item = list_get(node)); node = list_next(node), i++)
		{
			if (item->type == FILE_TYPE_MENU || !(item->flags & SAVE_FLAG_PS3))
				continue;

			fprintf(f, "<tr><td><a href=\"/zip/%s.zip\">%s</a></td>", item->dir_name, item->name);
			fprintf(f, "<td><button type=\"button\" id=\"btn%d\" onclick=\"show(%d,'/icon/%s.png')\">Show Icon</button>", i, i, item->dir_name);
			fprintf(f, "<img id=\"img%d\" alt=\"%s\" width=\"320\" height=\"176\"></td>", i, item->name);
			fprintf(f, "<td>%s</td>", item->title_id);
			fprintf(f, "<td>%s</td>", item->dir_name);
			fprintf(f, "<td>%.3s</td></tr>", selected_entry->path + 5);
		}

		fprintf(f, "</tbody></table><footer style=\"font-family: sans-serif; font-size: 0.8em; font-style: italic; color: #888888;\">Generated by <a href=\"https://github.com/bucanero/apollo-ps3\">Apollo Save Tool v" APOLLO_VERSION "</a> - PlayStation 3</footer></body></html>");
		fclose(f);
		return 1;
	}

	// http://ps3-ip:8080/PS3/games.txt
	if (wildcard_match(req->resource, "/PS3/games.txt"))
	{
		asprintf(&out->data, "%s%s", APOLLO_LOCAL_CACHE, "web_games.txt");

		FILE* f = fopen(out->data, "w");
		if (!f)
			return 0;

		for (node = list_head(list); (item = list_get(node)); node = list_next(node))
		{
			if (item->type == FILE_TYPE_MENU || !(item->flags & SAVE_FLAG_PS3))
				continue;

			fprintf(f, "%s=%s\n", item->title_id, item->name);
		}

		fclose(f);
		return 1;
	}

	// http://ps3-ip:8080/PS3/BLUS12345/saves.txt
	if (wildcard_match(req->resource, "/PS3/\?\?\?\?\?\?\?\?\?/saves.txt"))
	{
		asprintf(&out->data, "%sweb%.9s_saves.txt", APOLLO_LOCAL_CACHE, req->resource + 5);

		FILE* f = fopen(out->data, "w");
		if (!f)
			return 0;

		int i = 0;
		for (node = list_head(list); (item = list_get(node)); node = list_next(node), i++)
		{
			if (item->type == FILE_TYPE_MENU || !(item->flags & SAVE_FLAG_PS3) || strncmp(item->title_id, req->resource + 5, 9))
				continue;

			fprintf(f, "%08d.zip=(%s) %s\n", i, item->dir_name, item->name);
		}

		fclose(f);
		return 1;
	}

	// http://ps3-ip:8080/PS3/BLUS12345/00000000.zip
	if (wildcard_match(req->resource, "/PS3/\?\?\?\?\?\?\?\?\?/*.zip"))
	{
		int id = 0;

		sscanf(req->resource + 15, "%08d", &id);
		item = list_get_item(list, id);

		asprintf(&out->data, "%s%s.zip", APOLLO_LOCAL_CACHE, item->dir_name);
		zip_savegame(item->dir_name, item->path, out->data);

		return (file_exists(out->data) == SUCCESS);
	}

	// http://ps3-ip:8080/zip/DIR-NAME.zip
	if (wildcard_match(req->resource, "/zip/*.zip"))
	{
		char *folder, *path;

		asprintf(&out->data, "%s%s", APOLLO_LOCAL_CACHE, req->resource + 5);
		folder = strdup(req->resource + 5);
		*strrchr(folder, '.') = 0;
		asprintf(&path, "%s%s/", selected_entry->path, folder);

		zip_savegame(folder, path, out->data);
		free(folder);
		free(path);

		return (file_exists(out->data) == SUCCESS);
	}

	// http://ps3-ip:8080/icon/DIR-NAME.png
	if (wildcard_match(req->resource, "/icon/*.png"))
	{
		asprintf(&out->data, "%s%s", selected_entry->path, req->resource + 6);
		*strrchr(out->data, '.') = 0;
		strcat(out->data, "/ICON0.PNG");

		return (file_exists(out->data) == SUCCESS);
	}

	// http://ps3-ip:8080/PS3/BLUS12345/ICON0.PNG
	if (wildcard_match(req->resource, "/PS3/\?\?\?\?\?\?\?\?\?/ICON0.PNG"))
	{
		for (node = list_head(list); (item = list_get(node)); node = list_next(node))
		{
			if (item->type == FILE_TYPE_MENU || !(item->flags & SAVE_FLAG_PS3) || strncmp(item->title_id, req->resource + 5, 9))
				continue;

			asprintf(&out->data, "%sICON0.PNG", item->path);
			return (file_exists(out->data) == SUCCESS);
		}

		return 0;
	}

	return 0;
}

static void enableWebServer(web_handler_t handler, void* data, int port)
{
	union net_ctl_info ip_info;

	memset(&ip_info, 0, sizeof(ip_info));
	netCtlGetInfo(NET_CTL_INFO_IP_ADDRESS, &ip_info);
	LOG("Starting local web server %s:%d ...", ip_info.ip_address, port);

	if (web_server_start(port, handler, data))
	{
		show_message("%s http://%s:%d\n%s", _("Web Server listening on:"), ip_info.ip_address, port, _("Press OK to stop the Server."));
		web_server_stop();
	}
	else show_message(_("Error starting Web Server!"));
}

static void* ps3_host_callback(int id, uint32_t* size);

static void hostSavesLAN(void)
{
	char sys_name[64];
	int ps3, ps2, ps1, dc;
	union net_ctl_info ip_info;

	memset(&ip_info, 0, sizeof(ip_info));
	if (netCtlGetInfo(NET_CTL_INFO_IP_ADDRESS, &ip_info) < 0 || !ip_info.ip_address[0])
	{
		show_message(_("Error! No network connection"));
		return;
	}

	init_loading_screen("Reading saves...");
	snprintf(sys_name, sizeof(sys_name), "%s", (char*) ps3_host_callback(APOLLO_HOST_SYS_NAME, NULL));
	int ok = lan_host_start(sys_name);
	stop_loading_screen();

	if (!ok)
	{
		show_message(_("Error starting Web Server!"));
		return;
	}

	lan_host_count(&ps3, &ps2, &ps1, &dc);
	LOG("LAN host on http://%s:8080/db/", ip_info.ip_address);
	show_message("%s\n%s %s\n\nPS3: %d  PS2: %d  PS1: %d  DC: %d\n\n%s\n%s",
		_("Sharing saves on the LAN."), _("Host IP:"), ip_info.ip_address, ps3, ps2, ps1, dc,
		_("Other Apollo apps can find this system with \"Find saves on LAN\"."), _("Press OK to stop the Server."));

	init_loading_screen("Stopping server...");
	lan_host_stop();
	stop_loading_screen();
}

// Asks for the IP of a host that discovery didn't find, prefilled with this
// system's subnet ("192.168.1."). The port and path are always the standard
// ones (see lan_host_url_ip). Returns 1 with the IP, as a.b.c.d, in `ip`.
static int ask_host_ip(char* ip, size_t len)
{
	char text[32] = "", url[64];
	unsigned int a, b, c, d;
	char* dot;

	if (lan_local_ip(text, sizeof(text)) && (dot = strrchr(text, '.')) != NULL)
		dot[1] = 0;
	else
		text[0] = 0;

	if (!osk_dialog_get_text(_("Enter the host's IP address"), text, sizeof(text)))
		return 0;

	if (!lan_host_url_ip(text, url, sizeof(url)) || sscanf(text, "%u.%u.%u.%u", &a, &b, &c, &d) != 4)
	{
		show_message("%s\n%s", _("Error! Invalid IP address:"), text);
		return 0;
	}

	snprintf(ip, len, "%u.%u.%u.%u", a, b, c, d);
	return 1;
}

#define LAN_MAX_HOSTS   8

// Finds the Apollo hosts on the LAN and lets the user pick one. The menu then
// opens the Online DB on that host (see lan_connect_request).
static void connectLAN(void)
{
	lan_disc_host_t hosts[LAN_MAX_HOSTS];
	char labels[LAN_MAX_HOSTS][128];
	const char* opts[LAN_MAX_HOSTS + 2];
	char sys_name[64], url[256], ip[16];
	int n, sel, ok, port = LAN_HOST_PORT;

	snprintf(sys_name, sizeof(sys_name), "%s", (char*) ps3_host_callback(APOLLO_HOST_SYS_NAME, NULL));

	init_loading_screen("Searching for hosts...");
	n = lan_find_hosts(sys_name, hosts, LAN_MAX_HOSTS);
	stop_loading_screen();

	if (n < 0)
	{
		show_message(_("Error! No network connection"));
		return;
	}

	for (int i = 0; i < n; i++)
	{
		char name[64] = "", plat[8] = "?";

		lan_disc_get_field(hosts[i].info, "name", name, sizeof(name));
		lan_disc_get_field(hosts[i].info, "plat", plat, sizeof(plat));
		LOG("[LAN client] %s: %s", hosts[i].ip, hosts[i].info);

		if (name[0])
			snprintf(labels[i], sizeof(labels[i]), "%s  -  %.40s (%s)", hosts[i].ip, name, plat);
		else
			snprintf(labels[i], sizeof(labels[i]), "%s  (%s)", hosts[i].ip, plat);
		opts[i] = labels[i];
	}
	opts[n] = _("Enter host IP manually");
	opts[n + 1] = NULL;

	// none found: discovery may be blocked on this network (AP or client
	// isolation), while the host can still be reached at its IP
	if (n == 0)
		sel = show_dialog(DIALOG_TYPE_YESNO, "%s\n%s\n\n%s", _("No Apollo hosts found on the LAN."),
			_("Start \"Share saves on LAN\" on the other system, and try again."), _("Enter the host's IP address?")) ? 0 : -1;
	else
		sel = show_multi_dialog(opts, _("Select a host"));

	if (sel < 0)
		return;

	// the last option: a host's IP, typed in
	if (sel == n)
	{
		if (!ask_host_ip(ip, sizeof(ip)) || !lan_host_url_ip(ip, url, sizeof(url)))
			return;
		port = LAN_HOST_PORT;
	}
	else
	{
		char p[8] = "8080";

		lan_disc_get_field(hosts[sel].info, "port", p, sizeof(p));
		port = atoi(p);
		snprintf(ip, sizeof(ip), "%s", hosts[sel].ip);
		if (!lan_host_url(&hosts[sel], url, sizeof(url)))
			return;
	}

	if (strlen(url) >= sizeof(lan_db_url))
		return;

	// a system that answers discovery may still not serve saves (another
	// program on the port, a firewall): check before leaving this menu
	init_loading_screen("Connecting...");
	{
		// a short TCP connect first: some systems' HTTP downloads can't time
		// out while connecting (PS3: curl's sockets stay blocking)
		ok = lan_disc_tcp_check(ip, port, 3000) &&
			http_download(url, "", APOLLO_LOCAL_CACHE "lanhost.html", 0);
	}
	stop_loading_screen();
	unlink_secure(APOLLO_LOCAL_CACHE "lanhost.html");

	if (!ok)
	{
		show_message("%s\n%s", _("Error! The host isn't answering:"), url);
		return;
	}

	LOG("[LAN client] connecting to %s", url);
	strcpy(lan_db_url, url);
	lan_connect_request = 1;
}

static void* ps3_host_callback(int id, uint32_t* size)
{
	union net_ctl_info net_info;

	memset(host_buf, 0, sizeof(host_buf));

	switch (id)
	{
	case APOLLO_HOST_TEMP_PATH:
		if (size) *size = strlen(APOLLO_LOCAL_CACHE);
		return APOLLO_LOCAL_CACHE;

	case APOLLO_HOST_DATA_PATH:
		if (size) *size = strlen(APOLLO_DATA_PATH);
		return APOLLO_DATA_PATH;

	case APOLLO_HOST_SYS_NAME:
		if (sysUtilGetSystemParamString(SYSUTIL_SYSTEMPARAM_ID_NICKNAME, host_buf, SYSUTIL_SYSTEMPARAM_NICKNAME_SIZE) < 0)
			LOG("Error getting System nickname");

		if (size) *size = strlen(host_buf);
		return host_buf;

	case APOLLO_HOST_PSID:
		memcpy(host_buf, apollo_config.psid, 16);
		if (size) *size = 16;
		return host_buf;

	case APOLLO_HOST_ACCOUNT_ID:
		memcpy(host_buf, &apollo_config.account_id, 8);
		if (size) *size = 8;
		return host_buf;

	case APOLLO_HOST_USERNAME:
		if (sysUtilGetSystemParamString(SYSUTIL_SYSTEMPARAM_ID_CURRENT_USERNAME, host_buf, SYSUTIL_SYSTEMPARAM_CURRENT_USERNAME_SIZE) < 0)
			LOG("Error getting Username");

		if (size) *size = strlen(host_buf);
		return host_buf;

	case APOLLO_HOST_LAN_ADDR:
	case APOLLO_HOST_WLAN_ADDR:
		memset(&net_info, 0, sizeof(net_info));
		if (netCtlGetInfo(NET_CTL_INFO_ETHER_ADDR, &net_info) < 0)
			LOG("Error getting Wlan Ethernet Address");

		memcpy(host_buf, net_info.ether_addr.data, NET_CTL_ETHER_ADDR_LEN);
		if (size) *size = NET_CTL_ETHER_ADDR_LEN;
		return host_buf;
	}

	if (size) *size = 1;
	return host_buf;
}

static void copyAllSavesHDD(const save_entry_t* save, int all)
{
	int done = 0, err_count = 0;
	list_node_t *node;
	save_entry_t *item;
	uint64_t progress = 0;
	list_t *list = ((void**)save->dir_name)[0];

	init_progress_bar(_("Copying all saves..."), save->path);

	LOG("Copying all saves from '%s' to HDD...", save->path);
	for (node = list_head(list); (item = list_get(node)); node = list_next(node))
	{
		progress++;
		update_progress_bar(progress, list_count(list), item->name);
		if (item->type != FILE_TYPE_MENU && (item->flags & SAVE_FLAG_PS3) && (all || item->flags & SAVE_FLAG_SELECTED))
			(_copy_save_hdd(item) ? done++ : err_count++);
	}

	end_progress_bar();

	show_message("%d/%d %s", done, done+err_count, _("Saves copied to HDD"));
}

static void extractArchive(const char* file_path)
{
	int ret = 0;
	char exp_path[256];

	strncpy(exp_path, file_path, sizeof(exp_path));
	*strrchr(exp_path, '.') = 0;

	switch (strrchr(file_path, '.')[1])
	{
	case 'z':
	case 'Z':
		/* ZIP */
		strcat(exp_path, "/");
		ret = extract_zip(file_path, exp_path);
		break;

	case 'r':
	case 'R':
		/* RAR */
		ret = extract_rar(file_path, exp_path);
		break;

	case '7':
		/* 7-Zip */
		ret = extract_7zip(file_path, exp_path);
		break;

	default:
		break;
	}

	if (ret)
		show_message("%s\n%s", _("All files extracted to:"), exp_path);
	else
		show_message(_("Error: %s couldn't be extracted"), file_path);
}

static void exportLicensesZip(int dst)
{
	char* export_file;
	char* lic_path;
	char* tmp;
	char exp_path[256];

	_set_dest_path(exp_path, dst, PS3_EXPORT_PATH);
	if (mkdirs(exp_path) != SUCCESS)
	{
		show_message("%s\n%s", _("Error! Export folder is not available:"), exp_path);
		return;
	}

	init_loading_screen("Exporting user licenses...");

	asprintf(&export_file, "%s" "licenses_%08d.zip", exp_path, apollo_config.user_id);
	asprintf(&lic_path, EXDATA_PATH_HDD, apollo_config.user_id);

	tmp = strdup(lic_path);
	*strrchr(tmp, '/') = 0;

	zip_directory(tmp, lic_path, export_file);

	sprintf(export_file, "%s" OWNER_XML_FILE, exp_path);
	save_xml_owner(export_file);

	sprintf(export_file, "%s" "idps.hex", exp_path);
	write_buffer(export_file, (u8*) apollo_config.idps, 16);
	file_chmod(export_file);

	free(export_file);
	free(lic_path);
	free(tmp);

	stop_loading_screen();
	show_message("%s\n%slicenses_%08d.zip", _("Licenses successfully saved to:"), exp_path, apollo_config.user_id);
}

static void exportFlashZip(int dst)
{
	char* export_file;
	char exp_path[256];

	_set_dest_path(exp_path, dst, PS3_EXPORT_PATH);
	if (mkdirs(exp_path) != SUCCESS)
	{
		show_message("%s\n%s", _("Error! Export folder is not available:"), exp_path);
		return;
	}

	init_loading_screen("Exporting /dev_flash2.zip ...");

	asprintf(&export_file, "%s" "dev_flash2.zip", exp_path);
	zip_directory("/dev_flash2", "/dev_flash2/", export_file);

	sprintf(export_file, "%s" OWNER_XML_FILE, exp_path);
	save_xml_owner(export_file);

	sprintf(export_file, "%s" "idps.hex", exp_path);
	write_buffer(export_file, (u8*) apollo_config.idps, 16);
	file_chmod(export_file);

	free(export_file);

	stop_loading_screen();
	show_message("%s\n%sdev_flash2.zip", _("Files successfully saved to:"), exp_path);
}

static void exportTrophiesZip(int dst)
{
	int ret;
	char* export_file;
	char* trp_path;
	char* tmp;
	char exp_path[256];

	_set_dest_path(exp_path, dst, PS3_EXPORT_PATH);
	if (mkdirs(exp_path) != SUCCESS)
	{
		show_message("%s\n%s", _("Error! Export folder is not available:"), exp_path);
		return;
	}

	init_loading_screen("Exporting Trophies ...");

	asprintf(&export_file, "%s" "trophies_%08d.zip", exp_path, apollo_config.user_id);
	asprintf(&trp_path, TROPHY_PATH_HDD, apollo_config.user_id);

	tmp = strdup(trp_path);
	*strrchr(tmp, '/') = 0;

	ret = zip_directory(tmp, trp_path, export_file);

	sprintf(export_file, "%s" OWNER_XML_FILE, exp_path);
	save_xml_owner(export_file);

	free(export_file);
	free(trp_path);
	free(tmp);

	stop_loading_screen();
	if (!ret)
	{
		show_message(_("Error! Failed to export Trophies to Zip"));
		return;
	}

	show_message("%s\n%strophies_%08d.zip", _("Trophies successfully saved to:"), exp_path, apollo_config.user_id);
}

static void importTrophy(const char* src_path)
{
	char *tmp;
	char dst_path[256];

	snprintf(dst_path, sizeof(dst_path), TROPHY_PATH_HDD, apollo_config.user_id);
	if (mkdirs(dst_path) != SUCCESS)
	{
		show_message("%s\n%s", _("Error! Trophy folder is not available:"), dst_path);
		return;
	}

	tmp = strdup(src_path);
	*strrchr(tmp, '/') = 0;
	*strrchr(tmp, '/') = 0;
	LOG("Copying <%s> to %s...", src_path, dst_path);

	init_loading_screen("Importing trophy...");
	copy_directory(tmp, src_path, dst_path);
	stop_loading_screen();

	show_message("%s\n%s", _("Trophy successfully copied to:"), dst_path);
	free(tmp);
}

/* <folder><VMU file name>_<date>.dci, with the name made safe for FAT */
static void get_vmu_dci_path(char* path, const char* filename)
{
	struct tm t;
	char *p = strrchr(path, '/') + 1;

	for (; *filename; filename++)
		*p++ = (isalnum((uint8_t)*filename) || *filename == '_' || *filename == '-') ? *filename : '_';

	gmtime_r(&(time_t){time(NULL)}, &t);
	sprintf(p, "_%d-%02d-%02d_%02d%02d%02d.dci",
		t.tm_year+1900, t.tm_mon+1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
}

static void exportAllSavesVMC(const save_entry_t* save, int dev, int all)
{
	char outPath[256];
	int done = 0, err_count = 0;
	list_node_t *node;
	save_entry_t *item;
	uint64_t progress = 0;
	list_t *list = ((void**)save->dir_name)[0];

	init_progress_bar(_("Exporting all VMC saves..."), save->path);
	_set_dest_path(outPath, dev, (save->flags & SAVE_FLAG_DC) ? DC_IMP_PATH_USB : PSV_SAVES_PATH_USB);
	mkdirs(outPath);

	LOG("Exporting all saves from '%s' to %s...", save->path, outPath);
	for (node = list_head(list); (item = list_get(node)); node = list_next(node))
	{
		update_progress_bar(progress++, list_count(list), item->name);
		if (!all && !(item->flags & SAVE_FLAG_SELECTED))
			continue;

		switch (item->type)
		{
		case FILE_TYPE_PS1:
			(saveSingleSave(outPath, item->blocks, PS1SAVE_PSV) ? done++ : err_count++);
			break;

		case FILE_TYPE_PS2:
			(vmc_export_psv(item->dir_name, outPath) ? done++ : err_count++);
			break;

		case FILE_TYPE_DC:
			(dccard_export_vmi(item->blocks, outPath) ? done++ : err_count++);
			break;
		
		default:
			break;
		}
	}

	end_progress_bar();

	show_message("%d/%d %s\n%s", done, done+err_count, _("Saves exported to:"), outPath);
}

static void exportVmcSave(const save_entry_t* save, int type, int dst_id)
{
	char outPath[256];
	struct tm t;

	_set_dest_path(outPath, dst_id, (type == PS1SAVE_PSV) ? PSV_SAVES_PATH_USB : PS1_IMP_PATH_USB);
	mkdirs(outPath);
	if (type != PS1SAVE_PSV)
	{
		// build file path
		gmtime_r(&(time_t){time(NULL)}, &t);
		sprintf(strrchr(outPath, '/'), "/%s_%d-%02d-%02d_%02d%02d%02d.%s", save->title_id,
			t.tm_year+1900, t.tm_mon+1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec,
			(type == PS1SAVE_MCS) ? "mcs" : "psx");
	}

	if (saveSingleSave(outPath, save->blocks, type))
		show_message("%s\n%s", _("Save successfully exported to:"), outPath);
	else
		show_message("%s\n%s", _("Error exporting save:"), save->path);
}

static void exportVmuSave(const save_entry_t* save, int type, int dst_id)
{
	int ret;
	char outPath[256];

	_set_dest_path(outPath, dst_id, DC_IMP_PATH_USB);
	mkdirs(outPath);

	if (type == FILE_TYPE_DCI)
	{
		get_vmu_dci_path(outPath, save->dir_name);
		ret = dccard_export_dci(save->blocks, outPath);
	}
	else
		ret = dccard_export_vmi(save->blocks, outPath);

	if (ret)
		show_message("%s\n%s", _("Save successfully exported to:"), outPath);
	else
		show_message("%s\n%s", _("Error exporting save:"), save->path);
}

static void exportVmuImage(const save_entry_t* save)
{
	char outPath[256];
	int dcm = !dccard_is_dcm();

	snprintf(outPath, sizeof(outPath), "%s", save->path);
	if (strrchr(outPath, '.') > strrchr(outPath, '/'))
		*strrchr(outPath, '.') = 0;
	strncat(outPath, dcm ? ".DCM" : ".BIN", sizeof(outPath) - strlen(outPath) - 1);

	if (dccard_save_as(outPath, dcm))
		show_message("%s\n%s", _("Memory card successfully exported to:"), outPath);
	else
		show_message("%s\n%s", _("Error exporting memory card:"), save->path);
}

static void resignPSVfile(const char* psv_path)
{
	init_loading_screen("Resigning PSV file...");
	psv_resign(psv_path);
	stop_loading_screen();

	show_message(_("File successfully resigned!"));
}

static void activateAccount(const char* ex_path)
{
	int ret;
	char path[256];
	char account_id[SFO_ACCOUNT_ID_SIZE+1];

	snprintf(path, sizeof(path), "%s" "act.dat", ex_path);
	if (file_exists(path) == SUCCESS)
	{
		show_message(_("Error! The account already has an act.dat"));
		return;
	}

	if (mkdirs(ex_path) != SUCCESS)
	{
		show_message("%s\n%s", _("Error! Folder is not available:"), ex_path);
		return;
	}

	snprintf(account_id, sizeof(account_id), "%016lx", 0x6F6C6C6F70610000 + (~apollo_config.user_id & 0xFFFF));
	if ((apollo_config.account_id = get_account_id(apollo_config.user_id)) == 0 && (
		!osk_dialog_get_text(_("Enter the Account ID"), account_id, sizeof(account_id)) ||
		!sscanf(account_id, "%lx", &apollo_config.account_id)))
	{
		show_message(_("Error! Account ID is not valid"));
		return;
	};

	init_loading_screen("Activating PS3...");
	if (!create_fake_account(apollo_config.user_id, apollo_config.account_id))
	{
		stop_loading_screen();
		show_message(_("Error! Fake Account could not be assigned to xRegistry.sys"));
		return;
	}

	ret = create_actdat(ex_path, apollo_config.account_id);
	stop_loading_screen();

	if (!ret)
	{
		show_message(_("Error! Account could not be activated!"));
		return;
	}

	save_app_settings(&apollo_config);

	// wMM workaround to restore offline act.dat on HEN start
	if (is_ps3hen())
	{
		FILE* f = fopen("/dev_hdd0/boot_init.txt", "a");
		if (f)
		{
			fprintf(f, "\ncopy %s" "act.bak=%s" "act.dat\n", ex_path, ex_path);
			fclose(f);
		}
	}

	show_message("%s\n%s", _("Account successfully activated!"), _("A system reboot is required"));
}

static void exportPSVfile(const char* in_file, int type, uint8_t dst)
{
	int ret;
	char out_path[256];

	_set_dest_path(out_path, dst, (type == FILE_TYPE_MCS) ? PS1_IMP_PATH_USB : PS2_IMP_PATH_USB);
	if (mkdirs(out_path) != SUCCESS)
	{
		show_message("%s\n%s", _("Error! Export folder is not available:"), out_path);
		return;
	}

	init_loading_screen("Exporting PSV file...");

	if (type == FILE_TYPE_MCS)
		ret = ps1_psv2mcs(in_file, out_path);
	else
		ret = ps2_psv2psu(in_file, out_path);

	stop_loading_screen();
	if (ret)
		show_message("%s\n%s", _("File successfully saved to:"), out_path);
	else
		show_message(_("Error! Failed to export .%s file"), (type == FILE_TYPE_MCS) ? "MCS" : "PSU");
}

static void convertSavePSV(const char* save_path, int type)
{
	int ret;
	char out_path[256];

	snprintf(out_path, sizeof(out_path), "%s%s", selected_entry->path, PSV_SAVES_PATH_USB);
	if (mkdirs(out_path) != SUCCESS)
	{
		show_message("%s\n%s", _("Error! Export folder is not available:"), out_path);
		return;
	}

	init_loading_screen("Converting Save to PSV file...");

	switch (type)
	{
	case FILE_TYPE_MCS:
		ret = ps1_mcs2psv(save_path, out_path);
		break;

	case FILE_TYPE_PSX:
		ret = ps1_psx2psv(save_path, out_path);
		break;

	case FILE_TYPE_MAX:
		ret = ps2_max2psv(save_path, out_path);
		break;

	case FILE_TYPE_PSU:
		ret = ps2_psu2psv(save_path, out_path);
		break;

	case FILE_TYPE_CBS:
		ret = ps2_cbs2psv(save_path, out_path);
		break;

	case FILE_TYPE_XPS:
		ret = ps2_xps2psv(save_path, out_path);
		break;

	default:
		ret = 0;
		break;
	}

	stop_loading_screen();
	if (ret)
		show_message("%s\n%s", _("File successfully saved to:"), out_path);
	else
		show_message(_("Error! Failed to convert save file"));
}

static void importVM2file(const char* vme_file, const char* src_name)
{
	int ret;
	char srcfile[256];

	snprintf(srcfile, sizeof(srcfile), "%s%s", VMC_PS2_PATH_HDD, src_name);

	init_loading_screen("Importing VM2 card...");
	ret = mcio_vmcImportImage(srcfile);
	stop_loading_screen();

	if (ret == sceMcResSucceed)
		show_message("%s\n%s", _("File successfully imported to:"), vme_file);
	else
		show_message(_("Error! Failed to import PS2 memory card"));
}

static void importPS2VMC(const char* vmc_path, const char* vmc_file)
{
	char vm2file[256];
	char srcfile[256];

	snprintf(srcfile, sizeof(srcfile), "%s%s", vmc_path, vmc_file);
	snprintf(vm2file, sizeof(vm2file), "%s%s", VMC_PS2_PATH_HDD, vmc_file);
	strcpy(strrchr(vm2file, '.'), ".VM2");

	init_loading_screen("Importing PS2 memory card...");
	ps2_add_vmc_ecc(srcfile, vm2file);
	stop_loading_screen();

	show_message("%s\n%s", _("File successfully saved to:"), vm2file);
}

static void exportVM2raw(const char* vm2_file, int dst, int ecc)
{
	int ret;
	char dstfile[256];
	char dst_path[256];

	_set_dest_path(dst_path, dst, VMC_PS2_PATH_USB);
	if (mkdirs(dst_path) != SUCCESS)
	{
		show_message("%s\n%s", _("Error! Export folder is not available:"), dst_path);
		return;
	}

	snprintf(dstfile, sizeof(dstfile), "%s%s.%s", dst_path, vm2_file, ecc ? "VM2" : "vmc");

	init_loading_screen("Exporting PS2 memory card...");
	ret = mcio_vmcExportImage(dstfile, ecc);
	file_chmod(dstfile);
	stop_loading_screen();

	if (ret == sceMcResSucceed)
		show_message("%s\n%s", _("File successfully saved to:"), dstfile);
	else
		show_message(_("Error! Failed to export PS2 memory card"));
}

static void importPS2classicsCfg(const char* cfg_path, const char* cfg_file)
{
	char ps2file[256];
	char outfile[256];

	snprintf(ps2file, sizeof(ps2file), "%s%s", cfg_path, cfg_file);
	snprintf(outfile, sizeof(outfile), PS2ISO_PATH_HDD "%s", cfg_file);
	*strrchr(outfile, '.') = 0;
	strcat(outfile, ".ENC");

	init_progress_bar(_("Encrypting PS2 CONFIG..."), cfg_file);
	ps2_encrypt_image(1, ps2file, outfile);
	end_progress_bar();

	show_message("%s\n%s", _("File successfully saved to:"), outfile);
}

static void importPS2classics(const char* iso_path, const char* iso_file)
{
	char ps2file[256];
	char outfile[256];

	snprintf(ps2file, sizeof(ps2file), "%s%s", iso_path, iso_file);
	snprintf(outfile, sizeof(outfile), PS2ISO_PATH_HDD "%s", iso_file);
	*strrchr(outfile, '.') = 0;
	strcat(outfile, ".BIN.ENC");

	init_progress_bar(_("Encrypting PS2 ISO..."), iso_file);
	ps2_encrypt_image(0, ps2file, outfile);
	end_progress_bar();

	show_message("%s\n%s", _("File successfully saved to:"), outfile);
}

static void exportPS2classics(const char* enc_path, const char* enc_file, uint8_t dst)
{
	char path[256];
	char ps2file[256];
	char outfile[256];

	if (dst != STORAGE_HDD)
		_set_dest_path(path, dst, PS2ISO_PATH);
	else
		snprintf(path, sizeof(path), PS2ISO_PATH_HDD);

	snprintf(ps2file, sizeof(ps2file), "%s%s", enc_path, enc_file);
	snprintf(outfile, sizeof(outfile), "%s%s", path, enc_file);
	*strrchr(outfile, '.') = 0;
	strcat(outfile, ".ps2.iso");

	if (mkdirs(outfile) != SUCCESS)
	{
		show_message("%s\n%s", _("Error! Export folder is not available:"), outfile);
		return;
	}

	init_progress_bar(_("Decrypting PS2 BIN.ENC..."), enc_file);
	ps2_decrypt_image(0, ps2file, outfile);
	file_chmod(outfile);
	end_progress_bar();

	show_message("%s\n%s", _("File successfully saved to:"), outfile);
}

static void copyAllTrophies(const save_entry_t* save, int dst, int all)
{
	char exp_path[256];
	int done = 0, err_count = 0;
	list_node_t *node;
	save_entry_t *item;
	uint64_t progress = 0;
	list_t *list = ((void**)save->dir_name)[0];

	_set_dest_path(exp_path, dst, TROPHIES_PATH_USB);
	if (mkdirs(exp_path) != SUCCESS)
	{
		show_message("%s\n%s", _("Error! Export folder is not available:"), exp_path);
		return;
	}

	init_progress_bar(_("Copying trophies..."), exp_path);
	LOG("Copying all trophies from '%s'...", save->path);

	for (node = list_head(list); (item = list_get(node)); node = list_next(node))
	{
		update_progress_bar(progress++, list_count(list), item->name);
		if (item->type != FILE_TYPE_TRP || !(all || item->flags & SAVE_FLAG_SELECTED))
			continue;

		(_copy_save_usb(item, exp_path) ? done++ : err_count++);
	}
	end_progress_bar();

	show_message("%d/%d %s\n%s", done, done+err_count, _("Trophy Sets copied to:"), exp_path);
}

static void exportLicensesRap(const char* fname, uint8_t dest)
{
	DIR *d;
	struct dirent *dir;
	char lic_path[256];
	char exp_path[256];
	char msg[128] = "Exporting user licenses...";

	if (dest != STORAGE_HDD)
		_set_dest_path(exp_path, dest, PS3_LICENSE_PATH);
	else
		snprintf(exp_path, sizeof(exp_path), EXPORT_RAP_PATH_HDD);

	if (mkdirs(exp_path) != SUCCESS)
	{
		show_message("%s\n%s", _("Error! Export folder is not available:"), exp_path);
		return;
	}

	snprintf(lic_path, sizeof(lic_path), EXDATA_PATH_HDD, apollo_config.user_id);
	d = opendir(lic_path);
	if (!d)
		return;

    init_loading_screen(msg);

	LOG("Exporting RAPs from folder '%s'...", lic_path);
	while ((dir = readdir(d)) != NULL)
	{
		if (strcmp(dir->d_name, ".") != 0 && strcmp(dir->d_name, "..") != 0 &&
			(!fname || (strcmp(dir->d_name, fname) == 0)) &&
			strcmp(strrchr(dir->d_name, '.'), ".rif") == 0)
		{
			LOG("Exporting %s", dir->d_name);
			snprintf(msg, sizeof(msg), "Exporting %.36s...", dir->d_name);
			rif2rap((u8*) apollo_config.idps, lic_path, dir->d_name, exp_path);
		}
	}
	closedir(d);

    stop_loading_screen();
	show_message("%s\n%s", _("Files successfully copied to:"), exp_path);
}

static void importLicenses(const char* fname, const char* exdata_path)
{
	DIR *d;
	struct dirent *dir;
	char lic_path[256];

	if (dir_exists(exdata_path) != SUCCESS)
	{
		show_message("%s\n%s", _("Error! Import folder is not available:"), exdata_path);
		return;
	}

	snprintf(lic_path, sizeof(lic_path), EXDATA_PATH_HDD, apollo_config.user_id);
	d = opendir(exdata_path);
	if (!d)
		return;

    init_loading_screen("Importing user licenses...");

	LOG("Importing RAPs from folder '%s'...", exdata_path);
	while ((dir = readdir(d)) != NULL)
	{
		if (strcmp(dir->d_name, ".") != 0 && strcmp(dir->d_name, "..") != 0 &&
			(!fname || (strcmp(dir->d_name, fname)) == 0) &&
			strcasecmp(strrchr(dir->d_name, '.'), ".rap") == 0)
		{
			LOG("Importing %s", dir->d_name);
			rap2rif((u8*) apollo_config.idps, exdata_path, dir->d_name, lic_path);
		}
	}
	closedir(d);

    stop_loading_screen();
	show_message("%s\n%s", _("Files successfully copied to:"), lic_path);
}

static int apply_sfo_patches(save_entry_t* entry, sfo_patch_t* patch)
{
    option_value_t* optval;
    code_entry_t* code;
    char in_file_path[256];
    char tmp_dir[SFO_DIRECTORY_SIZE];
    u8 tmp_psid[SFO_PSID_SIZE];
    list_node_t* node;

    for (node = list_head(entry->codes); (code = list_get(node)); node = list_next(node))
    {
        if (!code->activated || code->type != PATCH_SFO)
            continue;

        LOG("Active: [%s]", code->name);

        switch (code->codes[0])
        {
        case SFO_UNLOCK_COPY:
            if (entry->flags & SAVE_FLAG_LOCKED)
                entry->flags ^= SAVE_FLAG_LOCKED;

            patch->flags = SFO_PATCH_FLAG_REMOVE_COPY_PROTECTION;
            break;

        case SFO_CHANGE_ACCOUNT_ID:
            if (entry->flags & SAVE_FLAG_OWNER)
                entry->flags ^= SAVE_FLAG_OWNER;

            optval = list_get_item(code->options[0].opts, code->options[0].sel);
            memcpy(patch->account_id, optval->value, SFO_ACCOUNT_ID_SIZE);
            break;

        case SFO_REMOVE_PSID:
            memset(tmp_psid, 0, SFO_PSID_SIZE);
            patch->psid = tmp_psid;
            break;

        case SFO_CHANGE_TITLE_ID:
            patch->directory = strstr(entry->path, entry->title_id);
            snprintf(in_file_path, sizeof(in_file_path), "%s", entry->path);
            strncpy(tmp_dir, patch->directory, SFO_DIRECTORY_SIZE);

            optval = list_get_item(code->options[0].opts, code->options[0].sel);
            strncpy(entry->title_id, optval->name, 9);
            strncpy(patch->directory, entry->title_id, 9);
            strncpy(tmp_dir, entry->title_id, 9);
            *strrchr(tmp_dir, '/') = 0;
            patch->directory = tmp_dir;

            LOG("Moving (%s) -> (%s)", in_file_path, entry->path);
            rename(in_file_path, entry->path);
            break;

        default:
            break;
        }

        code->activated = 0;
    }

    snprintf(in_file_path, sizeof(in_file_path), "%s" "PARAM.SFO", entry->path);
    LOG("Applying SFO patches '%s'...", in_file_path);

    return (patch_sfo(in_file_path, patch) == SUCCESS);
}

static int _is_decrypted(list_t* list, const char* fname)
{
	list_node_t *node;
	u8 *protected_file_id = get_secure_file_id(selected_entry->title_id, "UNPROTECTED");

	if (protected_file_id && (strncmp("UNPROTECTEDGAME", (char*)protected_file_id, 16) == 0))
		return 1;

	for (node = list_head(list); node; node = list_next(node))
		if (strcmp(list_get(node), fname) == 0)
			return 1;

	return 0;
}

// VMC save files are dumped to a temp file, as their names might not be valid on disk
static void _vmc_tmp_path(const save_entry_t *entry, const char* filename, char* path, size_t len)
{
	uint32_t hash = apollo_hash_fnv1((uint8_t*) entry->dir_name, strlen(entry->dir_name), 0x811C9DC5);

	hash = apollo_hash_fnv1((uint8_t*) filename, strlen(filename), hash);
	snprintf(path, len, APOLLO_LOCAL_CACHE "%08X.VMC", hash);
}

static int _vmc_is_dumped(list_t* list, const char* fname)
{
	list_node_t *node;

	for (node = list_head(list); node; node = list_next(node))
		if (strcmp(list_get(node), fname) == 0)
			return 1;

	return 0;
}

static int _vmc_dump_file(const save_entry_t *entry, const char* filename, const char* path)
{
	uint8_t* data;
	size_t size;
	int ret;

	LOG("Dumping VMC save file '%s/%s' to '%s'", entry->dir_name, filename, path);
	if (!vmc_read_save_file(entry, filename, &data, &size))
		return 0;

	ret = (write_buffer(path, data, size) == SUCCESS);
	free(data);

	return ret;
}

static int _vmc_inject_file(const save_entry_t *entry, const char* filename, const char* path)
{
	uint8_t* data;
	size_t size;
	int ret;

	LOG("Injecting '%s' to VMC save '%s/%s'...", path, entry->dir_name, filename);
	if (read_buffer(path, &data, &size) != SUCCESS)
		return 0;

	ret = vmc_write_save_file(entry, filename, data, size);
	free(data);

	return ret;
}

static int apply_cheat_patches(const save_entry_t *entry)
{
	int ret = 1;
	char tmpfile[256];
	char* filename;
	code_entry_t* code;
	uint8_t* protected_file_id;
	list_t* decrypted_files = list_alloc();
	list_node_t* node;

	init_loading_screen("Applying changes...");

	for (node = list_head(entry->codes); (code = list_get(node)); node = list_next(node))
	{
		if (!code->activated || (code->type != PATCH_GAMEGENIE && code->type != PATCH_BSD && code->type != PATCH_PYTHON))
			continue;

    	LOG("Active code: [%s]", code->name);

		if (strrchr(code->file, '\\'))
			filename = strrchr(code->file, '\\')+1;
		else
			filename = code->file;

		if (strchr(filename, '*'))
		{
			option_value_t* optval = list_get_item(code->options[0].opts, code->options[0].sel);
			filename = optval->name;
		}

		if (strncmp(code->file, "~extracted\\", 11) == 0)
			snprintf(tmpfile, sizeof(tmpfile), "%s", code->file);
		else if (entry->flags & SAVE_FLAG_VMC)
		{
			// PS1 and DC saves are a single file, named after the save
			if (entry->type != FILE_TYPE_PS2)
				filename = entry->dir_name;

			_vmc_tmp_path(entry, filename, tmpfile, sizeof(tmpfile));
			if (!_vmc_is_dumped(decrypted_files, filename))
			{
				if (!_vmc_dump_file(entry, filename, tmpfile))
				{
					LOG("Error: failed to dump (%s)", filename);
					ret = 0;
					continue;
				}
				list_append(decrypted_files, strdup(filename));
			}
		}
		else
		{
			snprintf(tmpfile, sizeof(tmpfile), "%s%s", entry->path, filename);

			if (!_is_decrypted(decrypted_files, filename))
			{
				LOG("Decrypting '%s'...", filename);
				protected_file_id = get_secure_file_id(entry->title_id, filename);

				if (decrypt_save_file(entry->path, filename, NULL, protected_file_id))
				{
					list_append(decrypted_files, strdup(filename));
				}
				else
				{
					LOG("Error: failed to decrypt (%s)", filename);
					ret = 0;
					continue;
				}
			}
		}

		if (!apollo_apply_code(tmpfile, code, &ps3_host_callback))
		{
			LOG("Error: failed to apply (%s)", code->name);
			ret = 0;
		}

		code->activated = 0;
	}

	for (node = list_head(decrypted_files); (filename = list_get(node)); node = list_next(node))
	{
		if (entry->flags & SAVE_FLAG_VMC)
		{
			_vmc_tmp_path(entry, filename, tmpfile, sizeof(tmpfile));
			if (!_vmc_inject_file(entry, filename, tmpfile))
			{
				LOG("Error: failed to inject (%s)", filename);
				ret = 0;
			}

			unlink_secure(tmpfile);
			free(filename);
			continue;
		}

		LOG("Encrypting '%s'...", filename);
		protected_file_id = get_secure_file_id(entry->title_id, filename);
		
		if (!encrypt_save_file(entry->path, filename, protected_file_id))
		{
			LOG("Error: failed to encrypt (%s)", filename);
			ret = 0;
		}

		free(filename);
	}

	list_free(decrypted_files);
	apollo_free_var_list();
	stop_loading_screen();

	return ret;
}

static void resignSave(save_entry_t* entry)
{
    char acct_id[SFO_ACCOUNT_ID_SIZE+1] = {0};
    sfo_patch_t patch = {
        .flags = 0,
        .user_id = apollo_config.user_id,
        .psid = (u8*) apollo_config.psid,
        .account_id = acct_id,
        .directory = NULL,
    };

    if (entry->flags & SAVE_FLAG_VMC)
    {
        LOG("Applying cheats to VMC save '%s'...", entry->name);
        if (!apply_cheat_patches(entry))
            show_message(_("Error! Cheat codes couldn't be applied"));
        else
            show_message(_("Save %s successfully modified!"), entry->title_id);

        // The memory card is written back when leaving the menu
        entry->flags |= SAVE_FLAG_UPDATED;
        return;
    }

    if (apollo_config.account_id)
        snprintf(patch.account_id, sizeof(acct_id), "%*lx", SFO_ACCOUNT_ID_SIZE, apollo_config.account_id);

    if (!apply_sfo_patches(entry, &patch))
        show_message(_("Error! Account changes couldn't be applied"));

    LOG("Applying cheats to '%s'...", entry->name);
    if (!apply_cheat_patches(entry))
        show_message(_("Error! Cheat codes couldn't be applied"));

    LOG("Resigning save '%s'...", entry->name);
    if (!pfd_util_init((u8*) apollo_config.idps, apollo_config.user_id, entry->title_id, entry->path) ||
        (pfd_util_process(PFD_CMD_UPDATE, 0) != SUCCESS))
        show_message(_("Error! Save %s couldn't be resigned"), entry->title_id);
    else
        show_message(_("Save %s successfully modified!"), entry->title_id);

    pfd_util_end();
}

static void resignAllSaves(const save_entry_t* save, int all)
{
	char sfoPath[256];
	char acct_id[SFO_ACCOUNT_ID_SIZE+1] = {0};
	int err_count = 0;
	list_node_t *node;
	save_entry_t *item;
	uint64_t progress = 0;
	list_t *list = ((void**)save->dir_name)[0];
	sfo_patch_t patch = {
		.flags = SFO_PATCH_FLAG_REMOVE_COPY_PROTECTION,
		.user_id = apollo_config.user_id,
		.psid = (u8*) apollo_config.psid,
		.account_id = acct_id,
		.directory = NULL,
	};

	if (apollo_config.account_id)
		snprintf(patch.account_id, sizeof(acct_id), "%*lx", SFO_ACCOUNT_ID_SIZE, apollo_config.account_id);

	init_progress_bar(_("Resigning all saves..."), save->path);

	LOG("Resigning all saves from '%s'...", save->path);
	for (node = list_head(list); (item = list_get(node)); node = list_next(node))
	{
		progress++;
		update_progress_bar(progress, list_count(list), item->name);
		if (item->type != FILE_TYPE_MENU && (item->flags & SAVE_FLAG_PS3) && (all || item->flags & SAVE_FLAG_SELECTED))
		{
			snprintf(sfoPath, sizeof(sfoPath), "%s" "PARAM.SFO", item->path);
			if (file_exists(sfoPath) != SUCCESS)
				continue;

			LOG("Patching SFO '%s'...", sfoPath);
			err_count += (patch_sfo(sfoPath, &patch) != SUCCESS);

			LOG("Resigning save '%s'...", item->path);
			if (!pfd_util_init((u8*) apollo_config.idps, apollo_config.user_id, item->title_id, item->path) ||
				(pfd_util_process(PFD_CMD_UPDATE, 0) != SUCCESS))
				LOG("Error! Save file couldn't be resigned");

			pfd_util_end();
		}
	}

	end_progress_bar();

	if (err_count)
		show_message(_("Error: %d Saves couldn't be resigned"), err_count);
	else
		show_message(_("All saves successfully resigned!"));
}

static int apply_trophy_account(const save_entry_t* entry)
{
	char sfoPath[256];
	char account_id[SFO_ACCOUNT_ID_SIZE+1];

	snprintf(account_id, sizeof(account_id), "%*lx", SFO_ACCOUNT_ID_SIZE, apollo_config.account_id);
	if (!apollo_config.account_id)
		memset(account_id, 0, SFO_ACCOUNT_ID_SIZE);

	snprintf(sfoPath, sizeof(sfoPath), "%s" "PARAM.SFO", entry->path);

	if (patch_sfo_trophy(sfoPath, account_id) != SUCCESS || !patch_trophy_account(entry->path, account_id))
		return 0;

	return 1;
}

static int apply_trophy_patches(const save_entry_t* entry)
{
	int ret = 1;
	uint32_t trophy_id;
	code_entry_t* code;
	list_node_t* node;

	init_loading_screen("Applying changes...");

	for (node = list_head(entry->codes); (code = list_get(node)); node = list_next(node))
	{
		if (!code->activated || (code->type != PATCH_TROP_UNLOCK && code->type != PATCH_TROP_LOCK))
			continue;

		trophy_id = *(uint32_t*)(code->file);
    	LOG("Active code: [%d] '%s'", trophy_id, code->name);

		if (!apply_trophy_patch(entry->path, trophy_id, (code->type == PATCH_TROP_UNLOCK)))
		{
			LOG("Error: failed to apply (%s)", code->name);
			ret = 0;
		}

		if (code->type == PATCH_TROP_UNLOCK)
		{
			code->type = PATCH_TROP_LOCK;
			code->name[1] = ' ';
		}
		else
		{
			code->type = PATCH_TROP_UNLOCK;
			code->name[1] = CHAR_TAG_LOCKED;
		}

		code->activated = 0;
	}

	stop_loading_screen();

	return ret;
}

static void resignTrophy(const save_entry_t* entry)
{
	LOG("Decrypting TROPTRNS.DAT ...");
	if (!decrypt_trophy_trns(entry->path))
	{
		LOG("Error: failed to decrypt TROPTRNS.DAT");
		return;
	}

    if (!apply_trophy_account(entry))
        show_message(_("Error! Account changes couldn't be applied"));

    LOG("Applying trophy changes to '%s'...", entry->name);
    if (!apply_trophy_patches(entry))
        show_message(_("Error! Trophy changes couldn't be applied"));

	LOG("Encrypting TROPTRNS.DAT ...");
	if (!encrypt_trophy_trns(entry->path))
	{
		LOG("Error: failed to encrypt TROPTRNS.DAT");
		return;
	}

    LOG("Resigning trophy '%s'...", entry->name);

    if (!pfd_util_init((u8*) apollo_config.idps, apollo_config.user_id, entry->title_id, entry->path) ||
        (pfd_util_process(PFD_CMD_UPDATE, 0) != SUCCESS))
        show_message(_("Error! Trophy %s couldn't be resigned"), entry->title_id);
    else
        show_message(_("Trophy %s successfully modified!"), entry->title_id);

    pfd_util_end();

	if ((file_exists("/dev_hdd0/mms/db.err") != SUCCESS) && show_dialog(DIALOG_TYPE_YESNO, _("Schedule Database rebuild on next boot?")))
	{
		LOG("Creating db.err file for database rebuild...");
		write_buffer("/dev_hdd0/mms/db.err", (u8*) "\x00\x00\x03\xE9", 4);
	}
}

static int _copy_save_file(const char* src_path, const char* dst_path, const char* filename)
{
	char src[256], dst[256];

	snprintf(src, sizeof(src), "%s%s", src_path, filename);
	snprintf(dst, sizeof(dst), "%s%s", dst_path, filename);

	return (copy_file(src, dst) == SUCCESS);
}

static void decryptSaveFile(const save_entry_t* entry, const char* filename)
{
	char path[256];

	snprintf(path, sizeof(path), APOLLO_TMP_PATH "%s/", entry->dir_name);
	mkdirs(path);

	if (_is_decrypted(NULL, filename))
	{
		_copy_save_file(entry->path, path, filename);
		show_message("%s %s\n%s\n%s%s", _("Save-game is not encrypted:"), entry->title_id, _("File was not decrypted:"), path, filename);
		return;
	}

	u8* protected_file_id = get_secure_file_id(entry->title_id, filename);

	LOG("Decrypt '%s%s' to '%s'...", entry->path, filename, path);

	if (decrypt_save_file(entry->path, filename, path, protected_file_id))
		show_message("%s\n%s%s", _("File successfully decrypted to:"), path, filename);
	else
		show_message(_("Error! File %s couldn't be decrypted"), filename);
}

static void encryptSaveFile(const save_entry_t* entry, const char* filename)
{
	char path[256];

	snprintf(path, sizeof(path), APOLLO_TMP_PATH "%s/%s", entry->dir_name, filename);

	if (file_exists(path) != SUCCESS)
	{
		show_message("%s\n%s", _("Error! Can't find decrypted save-game file:"), path);
		return;
	}
	*(strrchr(path, '/')+1) = 0;

	if (_is_decrypted(NULL, filename))
	{
		_copy_save_file(path, entry->path, filename);
		show_message("%s %s\n%s %s", _("Save-game is not encrypted:"), entry->title_id, _("File was not encrypted:"), filename);
		return;
	}

	u8* protected_file_id = get_secure_file_id(entry->title_id, filename);

	LOG("Encrypt '%s%s' to '%s'...", path, filename, entry->path);
	_copy_save_file(path, entry->path, filename);

	if (encrypt_save_file(entry->path, filename, protected_file_id))
		show_message("%s\n%s%s", _("File successfully encrypted to:"), entry->path, filename);
	else
		show_message(_("Error! File %s couldn't be encrypted"), filename);

	LOG("Resigning save '%s'...", entry->path);
	if (!pfd_util_init((u8*) apollo_config.idps, apollo_config.user_id, entry->title_id, entry->path) ||
		(pfd_util_process(PFD_CMD_UPDATE, 0) != SUCCESS))
		LOG("Error! Save file couldn't be resigned");

	pfd_util_end();
}

static void downloadLink(const char* path)
{
	char url[256] = "http://";
	char out_path[256];

	if (!osk_dialog_get_text(_("Download URL"), url, sizeof(url)))
		return;

	char *fname = strrchr(url, '/');
	snprintf(out_path, sizeof(out_path), "%s%s", path, fname ? ++fname : "download.bin");

	if (http_download(url, NULL, out_path, 1))
		show_message("%s\n%s", _("File successfully downloaded to:"), out_path);
	else
		show_message(_("Error! File couldn't be downloaded"));
}

static int deleteSave(const save_entry_t* save)
{
	int ret = 0;

	if (!show_dialog(DIALOG_TYPE_YESNO, _("Do you want to delete %s?"), save->dir_name))
		return 0;

	if (save->flags & SAVE_FLAG_PS1)
		ret = formatSave(save->blocks);

	else if (save->flags & SAVE_FLAG_PS2)
		ret = vmc_delete_save(save->dir_name);

	else if (save->flags & SAVE_FLAG_DC)
		ret = dccard_delete(save->blocks);

	else if (save->flags & SAVE_FLAG_PS3)
	{
		// USB saves only
		clean_directory(save->path, "");
		ret = (unlink_secure(save->path) == SUCCESS);
	}

	if (ret)
		show_message("%s\n%s", _("Save successfully deleted:"), save->dir_name);
	else
		show_message("%s\n%s", _("Error! Couldn't delete save:"), save->dir_name);

	return ret;
}

static char* get_title_name_icon(const save_entry_t* item)
{
	char *ret = NULL;
	char xml_name[32];
	char tmdb_url[256];
	char local_file[256];
	uint8_t hmac[20];

	LOG("Getting data for '%s'...", item->title_id);
	snprintf(xml_name, sizeof(xml_name), "%.9s_00.xml", item->title_id);
	calculate_hmac_hash((uint8_t*) xml_name, 12, TMDB_HMAC_Key, sizeof(TMDB_HMAC_Key), hmac);

	snprintf(tmdb_url, sizeof(tmdb_url), "http://tmdb.np.dl.playstation.net/tmdb/%.9s_00_%016" PRIX64 "%016" PRIX64 "%08" PRIX32 "/",
		item->title_id, ((uint64_t*)hmac)[0], ((uint64_t*)hmac)[1], ((uint32_t*)hmac)[4]);

	snprintf(local_file, sizeof(local_file), APOLLO_TMP_PATH "xml.ftp");
	if (!http_download(tmdb_url, xml_name, local_file, 0) || (ret = get_xml_title_name(local_file)) == NULL)
		ret = strdup(item->name);

	LOG("Get PS%d icon %s (%s)", item->type, item->title_id, ret);
	snprintf(local_file, sizeof(local_file), APOLLO_LOCAL_CACHE "%.9s.PNG", item->title_id);
	if (file_exists(local_file) == SUCCESS)
		return ret;

	if (!http_download(tmdb_url, "ICON0.PNG", local_file, 1))
	{
		snprintf(tmdb_url, sizeof(tmdb_url), "%sICON0.PNG", item->path);
		copy_file(tmdb_url, local_file);
	}

	return ret;
}

static char* get_title_icon_psx(const save_entry_t* entry)
{
	FILE* fp;
	uint8_t* icon = NULL;
	char *ret = NULL;
	char path[256];

	LOG("Getting data for '%s'...", entry->title_id);
	snprintf(path, sizeof(path), APOLLO_DATA_PATH "ps%dtitleid.txt", entry->type);
	fp = fopen(path, "r");
	if (fp)
	{
		while(!ret && fgets(path, sizeof(path), fp))
		{
			if (strncmp(path, entry->title_id, 9) != 0)
				continue;

			path[strlen(path)-1] = 0;
			ret = strdup(path+10);
		}
		fclose(fp);
	}

	if (!ret)
		ret = strdup(entry->name);

	LOG("Get PS%d icon %s (%s)", entry->type, entry->title_id, ret);
	snprintf(path, sizeof(path), APOLLO_LOCAL_CACHE "%.9s.PNG", entry->title_id);
	if (file_exists(path) == SUCCESS)
		return ret;

	fp = fopen(path, "wb");
	if (entry->type == FILE_TYPE_PS1)
	{
		icon = getIconRGBA(entry->blocks, 0);
		svpng(fp, 16, 16, icon, 1);
	}
	else
	{
		icon = getIconPS2(entry->dir_name, strrchr(entry->path, '\n')+1);
		svpng(fp, 256, 256, icon, 1);
	}
	free(icon);
	fclose(fp);

	return ret;
}

static int _upload_save_ftp(const save_entry_t* save)
{
	FILE* fp;
	char *tmp;
	char remote[256];
	char local[256];
	int ret = 0;
	struct tm t;

	init_loading_screen("Preparing upload...");

	snprintf(remote, sizeof(remote), "%s%016" PRIX64 "/PS%d/", apollo_config.ftp_url, apollo_config.account_id, save->type);
	ftp_download(remote, "games.txt", APOLLO_TMP_PATH "games.ftp", 0);

	snprintf(remote, sizeof(remote), "%s%016" PRIX64 "/PS%d/%s/", apollo_config.ftp_url, apollo_config.account_id, save->type, save->title_id);

	gmtime_r(&(time_t){time(NULL)}, &t);
	snprintf(local, sizeof(local), APOLLO_TMP_PATH "%s_%d-%02d-%02d-%02d%02d%02d.zip",
			(save->type == FILE_TYPE_PS3) ? save->dir_name : save->title_id,
			t.tm_year+1900, t.tm_mon+1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);

	if (save->type == FILE_TYPE_PS3)
	{
		ret = zip_savegame(save->dir_name, save->path, local);
	}
	else
	{
		tmp = malloc(256);
		if (save->type == FILE_TYPE_PS2)
			ret = vmc_export_psv(save->dir_name, APOLLO_TMP_PATH);
		else
			ret = saveSingleSave(APOLLO_TMP_PATH, save->blocks, PS1SAVE_PSV);

		get_psv_filename(tmp, APOLLO_TMP_PATH, save->dir_name);
		ret &= zip_file(tmp, local);
		unlink_secure(tmp);
		free(tmp);
	}

	stop_loading_screen();
	if (!ret)
	{
		LOG("Error! Couldn't zip save: %s", save->dir_name);
		return 0;
	}

	tmp = strrchr(local, '/')+1;
	uint32_t crc = file_crc32(local);

	LOG("Updating %s save index...", save->title_id);
	fp = fopen(APOLLO_TMP_PATH "saves.ftp", "w");
	if (fp)
	{
		fprintf(fp, "%s=[%s] %d-%02d-%02d %02d:%02d:%02d %s\r\n", tmp, save->dir_name,
				t.tm_year+1900, t.tm_mon+1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec, save->name);
		fclose(fp);
	}

	LOG("Updating .sfv CRC32: %08X", crc);
	fp = fopen(APOLLO_TMP_PATH "sfv.ftp", "w");
	if (fp)
	{
		fprintf(fp, "%s %08X\n", tmp, crc);
		fclose(fp);
	}

	ret = ftp_upload(local, remote, tmp, 1);
	unlink_secure(local);

	tmp = readTextFile(APOLLO_TMP_PATH "games.ftp");
	if (!tmp)
		tmp = strdup("");

	if (strstr(tmp, save->title_id) == NULL)
	{
		LOG("Updating games index...");
		free(tmp);
		tmp = (save->type == FILE_TYPE_PS3) ? get_title_name_icon(save) : get_title_icon_psx(save);

		snprintf(local, sizeof(local), APOLLO_LOCAL_CACHE "%.9s.PNG", save->title_id);
		ret &= ftp_upload(local, remote, (save->type == FILE_TYPE_PS3) ? "ICON0.PNG" : "icon0.png", 1);

		fp = fopen(APOLLO_TMP_PATH "games.ftp", "w");
		if (fp)
		{
			fprintf(fp, "%s=%s\r\n", save->title_id, tmp);
			fclose(fp);
		}

		init_loading_screen("Sync with FTP Server...");
		snprintf(local, sizeof(local), "%s%016" PRIX64 "/PS%d/", apollo_config.ftp_url, apollo_config.account_id, save->type);
		ret &= ftp_upload(APOLLO_TMP_PATH "games.ftp", local, "games.txt", 0);
	}
	else init_loading_screen("Sync with FTP Server...");

	free(tmp);

	ret &= ftp_upload(APOLLO_TMP_PATH "saves.ftp", remote, "saves.txt", 0);
	ret &= ftp_upload(APOLLO_TMP_PATH "sfv.ftp", remote, "checksum.sfv", 0);
	stop_loading_screen();

	return ret;
}

static void uploadSaveFTP(const save_entry_t* save)
{
	int ret = 0;

	if (!show_dialog(DIALOG_TYPE_YESNO, _("Do you want to upload %s?"), save->dir_name))
		return;

	ftp_init();
	ret = _upload_save_ftp(save);
	clean_directory(APOLLO_TMP_PATH, ".ftp");
	ftp_end();

	if (ret)
		show_message("%s\n%s", _("Save successfully uploaded:"), save->dir_name);
	else
		show_message("%s\n%s", _("Error! Couldn't upload save:"), save->dir_name);
}

static void uploadAllSavesFTP(const save_entry_t* save, int all)
{
	int done = 0, err_count = 0;
	list_node_t *node;
	save_entry_t *item;
	list_t *list = ((void**)save->dir_name)[0];

	if (!show_dialog(DIALOG_TYPE_YESNO, _("Do you want to upload the selected saves to FTP?")))
		return;

	ftp_init();
	LOG("Uploading all saves to FTP server...");
	for (node = list_head(list); (item = list_get(node)); node = list_next(node))
	{
		if (item->type != FILE_TYPE_PS3 || !(item->flags & SAVE_FLAG_HDD) || !(all || (item->flags & SAVE_FLAG_SELECTED)))
			continue;

		(_upload_save_ftp(item)) ? done++ : err_count++;
	}

	clean_directory(APOLLO_LOCAL_CACHE, ".ftp");
	ftp_end();

	show_message("%d/%d %s", done, done+err_count, _("Saves uploaded to FTP"));
}

static void import_mcr2vmp(const save_entry_t* save, const char* src)
{
	char mcrPath[256];
	uint8_t *data = NULL;
	size_t size = 0;

	snprintf(mcrPath, sizeof(mcrPath), "%s%s", VMC_PS2_PATH_HDD, src);
	read_buffer(mcrPath, &data, &size);

	if (openMemoryCardStream(data, size, 0))
		show_message("%s\n%s", _("Memory card successfully imported to:"), save->path);
	else
		show_message("%s\n%s", _("Error importing memory card:"), mcrPath);

	free(data);
}

static void export_vmp2mcr(const save_entry_t* save)
{
	char mcrPath[256];

	snprintf(mcrPath, sizeof(mcrPath), "%s%s", VMC_PS2_PATH_HDD, strrchr(save->path, '/') + 1);
	strcpy(strrchr(mcrPath, '.'), ".VM1");
	mkdirs(mcrPath);

	if (saveMemoryCard(mcrPath, PS1CARD_RAW, 0))
		show_message("%s\n%s", _("Memory card successfully exported to:"), mcrPath);
	else
		show_message("%s\n%s", _("Error exporting memory card:"), save->path);
}

static void export_vmc2save(const save_entry_t* save, int type, int dst_id)
{
	int ret = 0;
	char outPath[256];
	struct tm t;

	_set_dest_path(outPath, dst_id, (type == FILE_TYPE_PSV) ? PSV_SAVES_PATH_USB : PS2_IMP_PATH_USB);
	mkdirs(outPath);
	if (type != FILE_TYPE_PSV)
	{
		// build file path
		gmtime_r(&(time_t){time(NULL)}, &t);
		sprintf(strrchr(outPath, '/'), "/%s_%d-%02d-%02d_%02d%02d%02d.psu", save->title_id,
			t.tm_year+1900, t.tm_mon+1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
	}

	switch (type)
	{
	case FILE_TYPE_PSV:
		ret = vmc_export_psv(save->dir_name, outPath);
		break;

	case FILE_TYPE_PSU:
		ret = vmc_export_psu(save->dir_name, outPath);
		break;

	default:
		break;
	}

	if (ret)
		show_message("%s\n%s", _("Save successfully exported to:"), outPath);
	else
		show_message("%s\n%s", _("Error exporting save:"), save->path);
}

static void import_save2vmc(const char* src, int type)
{
	int ret = 0;

	init_loading_screen("Importing PS2 save...");
	switch (type)
	{
	case FILE_TYPE_PSV:
		ret = vmc_import_psv(src);
		break;

	case FILE_TYPE_PSU:
		ret = vmc_import_psu(src);
		break;

	case FILE_TYPE_CBS:
		ret = (ps2_cbs2psv(src, NULL) && vmc_import_psv(APOLLO_LOCAL_CACHE "tmp.psv"));
		unlink_secure(APOLLO_LOCAL_CACHE "tmp.psv");
		break;

	case FILE_TYPE_XPS:
		ret = (ps2_xps2psv(src, NULL) && vmc_import_psv(APOLLO_LOCAL_CACHE "tmp.psv"));
		unlink_secure(APOLLO_LOCAL_CACHE "tmp.psv");
		break;

	case FILE_TYPE_MAX:
		ret = (ps2_max2psv(src, NULL) && vmc_import_psv(APOLLO_LOCAL_CACHE "tmp.psv"));
		unlink_secure(APOLLO_LOCAL_CACHE "tmp.psv");
		break;

	default:
		break;
	}
	stop_loading_screen();

	if (ret)
		show_message("%s\n%s", _("Successfully imported to VMC:"), src);
	else
		show_message("%s\n%s", _("Error importing save:"), src);
}

void execCodeCommand(code_entry_t* code, const char* codecmd)
{
	option_value_t* optval;

	switch (codecmd[0])
	{
		case CMD_DECRYPT_FILE:
			optval = list_get_item(code->options[0].opts, code->options[0].sel);
			decryptSaveFile(selected_entry, optval->name);
			code->activated = 0;
			break;

		case CMD_DOWNLOAD_USB:
			downloadSave(selected_entry, code->file, codecmd[1]);
			code->activated = 0;
			break;

		case CMD_EXPORT_ZIP_USB:
			zipSave(selected_entry, codecmd[1]);
			code->activated = 0;
			break;

		case CMD_COPY_SAVE_USB:
			copySave(selected_entry, codecmd[1], (selected_entry->flags & SAVE_FLAG_PS3) ? PS3_SAVES_PATH_USB : PSP_SAVES_PATH_USB);
			code->activated = 0;
			break;

		case CMD_COPY_SAVE_HDD:
			copySaveHDD(selected_entry);
			code->activated = 0;
			break;

		case CMD_UPLOAD_SAVE:
			uploadSaveFTP(selected_entry);
			code->activated = 0;
			break;

		case CMD_UPLOAD_SAVES:
		case CMD_UPLOAD_ALL_SAVES:
			uploadAllSavesFTP(selected_entry, codecmd[0] == CMD_UPLOAD_ALL_SAVES);
			code->activated = 0;
			break;

		case CMD_EXP_EXDATA_USB:
			exportLicensesZip(codecmd[1]);
			code->activated = 0;
			break;

		case CMD_EXP_LICS_RAPS:
			exportLicensesRap(code->file, codecmd[1]);
			code->activated = 0;
			break;

		case CMD_CREATE_ACT_DAT:
			activateAccount(selected_entry->path);
			code->activated = 0;
			break;

		case CMD_EXP_TROPHY_USB:
			copySave(selected_entry, codecmd[1], TROPHIES_PATH_USB);
			code->activated = 0;
			break;

		case CMD_IMP_TROPHY_HDD:
			importTrophy(code->file);
			code->activated = 0;
			break;

		case CMD_ZIP_TROPHY_USB:
			exportTrophiesZip(codecmd[1]);
			code->activated = 0;
			break;

		case CMD_COPY_TROPHIES_USB:
		case CMD_COPY_ALL_TROP_USB:
			copyAllTrophies(selected_entry, codecmd[1], codecmd[0] == CMD_COPY_ALL_TROP_USB);
			code->activated = 0;
			break;

		case CMD_COPY_SAVES_USB:
		case CMD_COPY_ALL_SAVES_USB:
			copyAllSavesUSB(selected_entry, codecmd[1], codecmd[0] == CMD_COPY_ALL_SAVES_USB);
			code->activated = 0;
			break;

		case CMD_EXP_FLASH2_USB:
			exportFlashZip(codecmd[1]);
			code->activated = 0;
			break;

		case CMD_IMP_EXDATA_USB:
			importLicenses(code->file, selected_entry->path);
			code->activated = 0;
			break;

		case CMD_RESIGN_SAVE:
			resignSave(selected_entry);
			code->activated = 0;
			break;

		case CMD_RESIGN_SAVES:
		case CMD_RESIGN_ALL_SAVES:
			resignAllSaves(selected_entry, codecmd[0] == CMD_RESIGN_ALL_SAVES);
			code->activated = 0;
			break;

		case CMD_COPY_SAVES_HDD:
		case CMD_COPY_ALL_SAVES_HDD:
			copyAllSavesHDD(selected_entry, codecmd[0] == CMD_COPY_ALL_SAVES_HDD);
			code->activated = 0;
			break;

		case CMD_RESIGN_PSV:
			resignPSVfile(code->file);
			code->activated = 0;
			break;

		case CMD_IMP_PS2_VM2:
			optval = list_get_item(code->options[0].opts, code->options[0].sel);
			importVM2file(selected_entry->path, optval->name);
			code->activated = 0;
			break;

		case CMD_IMP_PS2_ISO:
			importPS2classics(selected_entry->path, code->file);
			code->activated = 0;
			break;

		case CMD_IMP_PS2_CONFIG:
			importPS2classicsCfg(selected_entry->path, code->file);
			code->activated = 0;
			break;

		case CMD_CONVERT_TO_PSV:
			convertSavePSV(code->file, codecmd[1]);
			code->activated = 0;
			break;

		case CMD_EXP_PS2_BINENC:
			exportPS2classics(selected_entry->path, code->file, codecmd[1]);
			code->activated = 0;
			break;

		case CMD_EXP_SAVE_PSV:
			exportPSVfile(code->file, code->options[0].id, codecmd[1]);
			code->activated = 0;
			break;

		case CMD_EXP_PS2_VM2:
		case CMD_EXP_VM2_RAW:
			exportVM2raw(code->file, codecmd[1], codecmd[0] == CMD_EXP_PS2_VM2);
			code->activated = 0;
			break;

		case CMD_RESIGN_VMP:
			if (vmp_resign(selected_entry->path))
				show_message("%s\n%s", _("Memory card successfully resigned:"), selected_entry->path);
			else
				show_message("%s\n%s", _("Error resigning memory card:"), selected_entry->path);
			code->activated = 0;
			break;

		case CMD_EXP_VMP2MCR:
			export_vmp2mcr(selected_entry);
			code->activated = 0;
			break;

		case CMD_EXP_SAVES_VMC:
		case CMD_EXP_ALL_SAVES_VMC:
			exportAllSavesVMC(selected_entry, codecmd[1], codecmd[0] == CMD_EXP_ALL_SAVES_VMC);
			code->activated = 0;
			break;

		case CMD_EXP_VMC1SAVE:
			exportVmcSave(selected_entry, code->options[0].id, codecmd[1]);
			code->activated = 0;
			break;

		case CMD_IMP_VMC1SAVE:
			if (openSingleSave(code->file, (int*) host_buf))
				show_message("%s\n%s", _("Save successfully imported:"), code->file);
			else
				show_message("%s\n%s", _("Error! Couldn't import save:"), code->file);

			selected_entry->flags |= SAVE_FLAG_UPDATED;
			code->activated = 0;
			break;

		case CMD_EXP_VMC2SAVE:
			export_vmc2save(selected_entry, code->options[0].id, codecmd[1]);
			code->activated = 0;
			break;

		case CMD_IMP_VMC2SAVE:
			import_save2vmc(code->file, codecmd[1]);
			selected_entry->flags |= SAVE_FLAG_UPDATED;
			code->activated = 0;
			break;

		case CMD_IMP_MCR2VMP:
			optval = list_get_item(code->options[0].opts, code->options[0].sel);
			import_mcr2vmp(selected_entry, optval->name);
			selected_entry->flags |= SAVE_FLAG_UPDATED;
			code->activated = 0;
			break;

		case CMD_EXP_VMUSAVE:
			exportVmuSave(selected_entry, code->options[0].id, codecmd[1]);
			code->activated = 0;
			break;

		case CMD_EXP_VMU_IMAGE:
			exportVmuImage(selected_entry);
			code->activated = 0;
			break;

		case CMD_IMP_VMUSAVE:
			if (dccard_import_save(code->file))
			{
				show_message("%s\n%s", _("Save successfully imported:"), code->file);
				selected_entry->flags |= SAVE_FLAG_UPDATED;
			}
			else
				show_message("%s\n%s", _("Error! Couldn't import save:"), code->file);

			code->activated = 0;
			break;

		case CMD_IMP_PS2VMC_USB:
			importPS2VMC(selected_entry->path, code->file);
			selected_entry->flags |= SAVE_FLAG_UPDATED;
			code->activated = 0;
			break;

		case CMD_DELETE_SAVE:
			if (deleteSave(selected_entry))
				selected_entry->flags |= SAVE_FLAG_UPDATED;
			else
				code->activated = 0;
			break;

		case CMD_IMPORT_DATA_FILE:
			optval = list_get_item(code->options[0].opts, code->options[0].sel);
			encryptSaveFile(selected_entry, optval->name);
			code->activated = 0;
			break;

		case CMD_RESIGN_TROPHY:
			resignTrophy(selected_entry);
			code->activated = 0;
			break;

		case CMD_SAVE_WEB_SERVER:
			enableWebServer(webReqHandler, ((void**)selected_entry->dir_name)[0], 8080);
			code->activated = 0;
			break;

		case CMD_EXTRACT_ARCHIVE:
			extractArchive(code->file);
			code->activated = 0;
			break;

		case CMD_URL_DOWNLOAD:
			downloadLink(selected_entry->path);
			code->activated = 0;
			break;

		case CMD_NET_WEBSERVER:
			enableWebServer(web_simple_handler, NULL, 8080);
			code->activated = 0;
			break;

		case CMD_NET_LAN_HOST:
			hostSavesLAN();
			code->activated = 0;
			break;

		case CMD_NET_LAN_CONNECT:
			connectLAN();
			code->activated = 0;
			break;

		default:
			break;
	}

}
