/*
*   LAN save sharing: host mode
*
*   Serves this system's saves to other Apollo apps on the LAN, in the Online
*   DB layout they already read (see ReadOnlineList / ReadOnlineSaves):
*
*     /db/<PLAT>/games.txt              TITLEID=Game name
*     /db/<PLAT>/<TITLEID>/saves.txt    <n>.zip=[folder] Save name
*     /db/<PLAT>/<TITLEID>/<n>.zip      the save, zipped on request
*     /db/PS3/<TITLEID>/ICON0.PNG       the title's icon (icon0.png for PS2, PS1 and DC)
*
*   PLAT is PS3 (zipped save folder), PS2 and PS1 (zipped .PSV) or DC (zipped
*   .VMI + .VMS), the same formats as the official Online DB, so a client only
*   needs its Online DB URL set to http://<this-ip>:8080/db/.
*
*   PS1, PS2 and DC saves are read from the memory card images on the HDD and
*   on USB. Their card is opened again when a save is downloaded; requests
*   that touch cards run one at a time.
*
*   The host also answers LAN discovery probes (UDP port 8099) while it runs.
*
*   Client: finds the hosts on the LAN, and points the Online DB menu at the
*   one the user picks (lan_db_url) until they leave it.
*/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <net/netctl.h>
#include <sysutil/sysutil.h>
#include <sys/thread.h>
#include <sys/mutex.h>
#include <mini18n.h>
#include <dbglogger.h>
#include <dbglogger_web.h>

#include "saves.h"
#include "common.h"
#include "settings.h"
#include "util.h"
#include "ps1card.h"
#include "mcio.h"
#include "dccard.h"
#include <lan_discovery.h>
#include "lan_host.h"
#include "ps2icon.h"
#include "svpng.h"

#define LAN_HOST_TMP        APOLLO_TMP_PATH "lanhost/"
#define LAN_HOST_WORK       LAN_HOST_TMP "work/"

// Apollo's discovery protocol (dbglogger's lan_discovery.h), set before every
// use: UDP port 8099 (not 987: the PS4 system uses it for Remote Play discovery)
#define APOLLO_DISCOVER_PORT    8099
#define APOLLO_DISCOVER_PROBE   "APOLLO? 1 "
#define APOLLO_DISCOVER_REPLY   "APOLLO! 1 "

static void apollo_discover_setup(void)
{
	lan_disc_setup(APOLLO_DISCOVER_PORT, APOLLO_DISCOVER_PROBE, APOLLO_DISCOVER_REPLY);
}

enum { HOST_PS3, HOST_PS2, HOST_PS1, HOST_DC, HOST_PLAT_COUNT };

static const char* plat_names[HOST_PLAT_COUNT] = { "PS3", "PS2", "PS1", "DC" };

typedef struct
{
	int plat;           // HOST_PS3 ...
	char key[24];       // title ID, safe for a URL path
	char* name;         // save name
	char* game;         // DC: the game's name in DATA/dcsavedb.txt, or NULL
	char* dir_name;     // PS3 save folder, PS2 save folder in the card, PS1/DC save file name
	char* path;         // PS3: save folder path; others: memory card image path
	char* where;        // "HDD", "USB 0", or the card's file name
	int slot;           // PS1 slot or DC directory index
	char* icon;         // PS2 card saves: the icon file in the save folder
} host_save_t;

static struct
{
	host_save_t* saves;
	int count, alloc;
	int per_plat[HOST_PLAT_COUNT];

	sys_mutex_t lock;
	int zip_id;
	char open_card[256];    // card currently opened for an export ("" if none)
	int open_plat;

	volatile int disc_run;
	sys_ppu_thread_t disc_tid;
	char disc_info[160];
} host;

char lan_db_url[256];
int lan_connect_request;

/* --- index --------------------------------------------------------------- */

static void make_key(char* out, size_t len, const char* title_id)
{
	size_t i = 0;

	if (!title_id || !title_id[0])
		title_id = "UNKNOWN";

	for (; *title_id && i + 1 < len; title_id++)
		out[i++] = (isalnum((uint8_t)*title_id) || *title_id == '-' || *title_id == '_') ? *title_id : '_';
	out[i] = 0;
}

/*
 * Dreamcast saves have no title ID: a game names its VMU files freely
 * (SONICADV_002, SONICADV_501, ...). DATA/dcsavedb.txt, from the update pack
 * (made from apollo-saves, the same index apollo-dc has built in), maps file
 * names to Saves DB games, so a game's saves are listed together:
 *   PATTERN <TAB> GAME_ID <TAB> Game name
 * most specific first: the first match wins. Read while the index is built.
 */
static char* dc_savedb;

// The Saves DB game of a VMU file: its ID in `id`, and its name (malloc'd)
static int dc_savedb_game(const char* vmu_name, char* id, size_t id_len, char** game)
{
	const char *line, *end, *tab, *tab2;
	char pattern[64];
	size_t len;

	for (line = dc_savedb; line && *line; line = end ? end + 1 : NULL)
	{
		end = strchr(line, '\n');
		len = end ? (size_t)(end - line) : strlen(line);
		if (len && line[len - 1] == '\r')
			len--;

		if (*line == '#' || (tab = memchr(line, '\t', len)) == NULL || (size_t)(tab - line) >= sizeof(pattern) ||
			(tab2 = memchr(tab + 1, '\t', len - (tab + 1 - line))) == NULL)
			continue;

		snprintf(pattern, sizeof(pattern), "%.*s", (int)(tab - line), line);
		if (!wildcard_match_icase(vmu_name, pattern))
			continue;

		snprintf(id, id_len, "%.*s", (int)(tab2 - tab - 1), tab + 1);
		*game = strndup(tab2 + 1, len - (tab2 + 1 - line));
		return 1;
	}

	return 0;
}

static void add_save(int plat, const save_entry_t* item, const char* path, const char* where, int slot)
{
	host_save_t* s;

	if (host.count == host.alloc)
	{
		int n = host.alloc ? host.alloc * 2 : 64;
		host_save_t* p = realloc(host.saves, n * sizeof(host_save_t));

		if (!p)
			return;
		host.saves = p;
		host.alloc = n;
	}

	s = &host.saves[host.count++];
	memset(s, 0, sizeof(*s));
	s->plat = plat;
	make_key(s->key, sizeof(s->key), item->title_id);
	// a DC save goes with its Saves DB game, if the index knows its file name
	if (plat == HOST_DC && item->dir_name)
	{
		char id[sizeof(s->key)];

		if (dc_savedb_game(item->dir_name, id, sizeof(id), &s->game))
			make_key(s->key, sizeof(s->key), id);
	}
	s->name = strdup(item->name ? item->name : "");
	s->dir_name = strdup(item->dir_name ? item->dir_name : "");
	s->path = strdup(path);
	s->where = strdup(where);
	s->slot = slot;
	// a PS2 card save's path is "<card>\n<folder>/\n<icon file>"
	if (plat == HOST_PS2 && item->path && strrchr(item->path, '\n'))
		s->icon = strdup(strrchr(item->path, '\n') + 1);
	host.per_plat[plat]++;
}

// Where a card's saves come from: "<where>: <folder>/<card file>". The file
// name alone repeats (SCEVMC0.VME in every PS2 Classics save, POPS's SLOT0.VMC).
static void card_label(char* out, size_t len, const char* where, const char* path)
{
	const char *file = strrchr(path, '/'), *dir = file;

	if (!file)
	{
		snprintf(out, len, "%s: %s", where, path);
		return;
	}

	while (dir > path && dir[-1] != '/')
		dir--;

	snprintf(out, len, "%s: %s", where, (dir > path) ? dir : file + 1);
}

// Adds the saves inside a memory card image
static void index_card(int plat, const char* card, const char* where)
{
	char label[128];
	list_t* list;
	list_node_t* node;
	save_entry_t* item;
	int type = (plat == HOST_PS2) ? FILE_TYPE_PS2 : (plat == HOST_PS1) ? FILE_TYPE_PS1 : FILE_TYPE_DC;

	LOG("[LAN host] reading %s card %s", plat_names[plat], card);
	list = (plat == HOST_PS2) ? ReadVmc2List(card) : (plat == HOST_PS1) ? ReadVmc1List(card) : ReadVmuList(card);
	if (!list)
		return;

	card_label(label, sizeof(label), where, card);
	for (node = list_head(list); (item = list_get(node)); node = list_next(node))
		if (item->type == type)
			add_save(plat, item, card, label, item->blocks);

	UnloadGameList(list);
	if (plat == HOST_PS2)
		mcio_vmcFinish();
}

// Adds a save list (the HDD's or a USB drive's): PS3 saves, and the saves in its memory cards
static void index_list(list_t* list, const char* where)
{
	list_node_t* node;
	save_entry_t* item;

	if (!list)
		return;

	for (node = list_head(list); (item = list_get(node)); node = list_next(node))
	{
		if (item->type == FILE_TYPE_PS3)
			add_save(HOST_PS3, item, item->path, where, 0);

		else if (item->type == FILE_TYPE_VMC)
		{
			if (item->flags & SAVE_FLAG_PS2)
				index_card(HOST_PS2, item->path, where);
			else if (item->flags & SAVE_FLAG_PS1)
				index_card(HOST_PS1, item->path, where);
			else if (item->flags & SAVE_FLAG_DC)
				index_card(HOST_DC, item->path, where);
		}
	}

	UnloadGameList(list);
}

static void free_index(void)
{
	for (int i = 0; i < host.count; i++)
	{
		free(host.saves[i].name);
		free(host.saves[i].game);
		free(host.saves[i].dir_name);
		free(host.saves[i].path);
		free(host.saves[i].where);
		free(host.saves[i].icon);
	}

	free(host.saves);
	host.saves = NULL;
	host.count = host.alloc = 0;
	memset(host.per_plat, 0, sizeof(host.per_plat));
}

static void build_index(void)
{
	char path[256];

	free_index();
	dc_savedb = readTextFile(APOLLO_DATA_PATH "dcsavedb.txt");

	snprintf(path, sizeof(path), USER_PATH_HDD, apollo_config.user_id);
	index_list(ReadUserList(path), "HDD");

	for (int i = 0; i < MAX_USB_DEVICES; i++)
	{
		char where[16];

		snprintf(path, sizeof(path), USB_PATH, i);
		if (dir_exists(path) != SUCCESS)
			continue;

		snprintf(where, sizeof(where), "USB %d", i);
		index_list(ReadUsbList(path), where);
	}

	free(dc_savedb);
	dc_savedb = NULL;

	LOG("[LAN host] %d saves: PS3 %d, PS2 %d, PS1 %d, DC %d", host.count,
		host.per_plat[HOST_PS3], host.per_plat[HOST_PS2], host.per_plat[HOST_PS1], host.per_plat[HOST_DC]);
}

/* --- exports ------------------------------------------------------------- */

static void close_card(void)
{
	if (host.open_card[0] && host.open_plat == HOST_PS2)
		mcio_vmcFinish();

	host.open_card[0] = 0;
}

static int open_card(const host_save_t* s)
{
	int ok;

	if (host.open_card[0] && host.open_plat == s->plat && strcmp(host.open_card, s->path) == 0)
		return 1;

	close_card();
	ok = (s->plat == HOST_PS2) ? (mcio_vmcInit(s->path) >= 0) :
		(s->plat == HOST_PS1) ? openMemoryCard(s->path, 0) : dccard_open(s->path);

	if (ok)
	{
		strncpy(host.open_card, s->path, sizeof(host.open_card) - 1);
		host.open_plat = s->plat;
	}

	return ok;
}

// Zips save `s` to a new file in LAN_HOST_TMP. Returns the malloc'd path, or NULL.
static char* export_save(const host_save_t* s)
{
	char* zip;
	int ok;

	sysMutexLock(host.lock, 0);

	if (asprintf(&zip, LAN_HOST_TMP "%d.zip", ++host.zip_id) < 0)
	{
		sysMutexUnlock(host.lock);
		return NULL;
	}

	if (s->plat == HOST_PS3)
		ok = zip_savegame(s->dir_name, s->path, zip);
	else
	{
		clean_directory(LAN_HOST_WORK, "");
		ok = open_card(s);

		if (ok && s->plat == HOST_PS2)
			ok = vmc_export_psv(s->dir_name, LAN_HOST_WORK);
		else if (ok && s->plat == HOST_PS1)
			ok = saveSingleSave(LAN_HOST_WORK, s->slot, PS1SAVE_PSV);
		else if (ok)
			ok = dccard_export_vmi(s->slot, LAN_HOST_WORK);

		// a flat zip of what the export wrote: one .PSV, or a .VMI and its .VMS
		ok = ok && zip_directory(LAN_HOST_TMP "work", LAN_HOST_WORK, zip);
		clean_directory(LAN_HOST_WORK, "");
	}

	sysMutexUnlock(host.lock);

	if (!ok || file_exists(zip) != SUCCESS)
	{
		LOG("[LAN host] error zipping %s save '%s'", plat_names[s->plat], s->dir_name);
		unlink_secure(zip);
		free(zip);
		return NULL;
	}

	return zip;
}

// A card save's icon as a new PNG file in LAN_HOST_TMP. Returns the malloc'd path, or NULL.
static char* export_icon(const host_save_t* s)
{
	uint8_t* rgba = NULL;
	char* png = NULL;
	int size = 0;
	FILE* fp;

	sysMutexLock(host.lock, 0);

	if (open_card(s))
	{
		switch (s->plat)
		{
		case HOST_PS1:
			rgba = getIconRGBA(s->slot, 0);
			size = 16;
			break;

		case HOST_PS2:
			rgba = s->icon ? getIconPS2(s->dir_name, s->icon) : NULL;
			size = PS2ICON_SIZE;
			break;

		case HOST_DC:
			rgba = dccard_get_icon(s->slot);
			size = 32;
			break;
		}
	}

	if (rgba && asprintf(&png, LAN_HOST_TMP "%d.png", ++host.zip_id) > 0 && (fp = fopen(png, "wb")) != NULL)
	{
		svpng(fp, size, size, rgba, 1);
		fclose(fp);
	}
	else
	{
		free(png);
		png = NULL;
	}

	sysMutexUnlock(host.lock);
	free(rgba);

	return png;
}

/* --- web ----------------------------------------------------------------- */

static int text_reply(web_response_t* out, char* buf, size_t len, const char* type)
{
	if (!buf)
		buf = strdup("");
	if (!buf)
		return 0;

	out->data = buf;
	out->size = len;
	strncpy(out->type, type, sizeof(out->type) - 1);
	return 1;
}

static int find_plat(const char* name, size_t len)
{
	for (int i = 0; i < HOST_PLAT_COUNT; i++)
		if (strlen(plat_names[i]) == len && strncmp(plat_names[i], name, len) == 0)
			return i;

	return -1;
}

// "/db/" page: what's shared, for a web browser
static int index_page(web_response_t* out)
{
	char* buf = NULL;
	size_t len = 0;

	web_printf(&buf, &len, "<html><head><meta charset=\"UTF-8\"><title>Apollo LAN host</title></head>"
		"<body style=\"font-family: sans-serif\"><h1>Apollo Save Tool - PlayStation 3</h1>"
		"<p>Set another Apollo app's Online DB URL to this page's address to browse these saves.</p><ul>");

	for (int p = 0; p < HOST_PLAT_COUNT; p++)
		web_printf(&buf, &len, "<li><a href=\"/db/%s/games.txt\">%s</a>: %d saves</li>", plat_names[p], plat_names[p], host.per_plat[p]);

	web_printf(&buf, &len, "</ul></body></html>");
	return text_reply(out, buf, len, ".html");
}

static int games_txt(int plat, web_response_t* out)
{
	char* buf = NULL;
	size_t len = 0;

	for (int i = 0; i < host.count; i++)
	{
		int seen = 0;

		if (host.saves[i].plat != plat)
			continue;

		// one line per title, named after its first save
		for (int j = 0; j < i && !seen; j++)
			seen = (host.saves[j].plat == plat && strcmp(host.saves[j].key, host.saves[i].key) == 0);

		if (!seen)
			web_printf(&buf, &len, "%s=%s\r\n", host.saves[i].key,
				host.saves[i].game ? host.saves[i].game : host.saves[i].name);
	}

	return text_reply(out, buf, len, ".txt");
}

static int saves_txt(int plat, const char* key, web_response_t* out)
{
	char* buf = NULL;
	size_t len = 0;

	for (int i = 0; i < host.count; i++)
	{
		const host_save_t* s = &host.saves[i];

		if (s->plat == plat && strcmp(s->key, key) == 0)
			web_printf(&buf, &len, "%d.zip=[%s] %s (%s)\r\n", i, s->dir_name, s->name, s->where);
	}

	return buf ? text_reply(out, buf, len, ".txt") : 0;
}

static int lan_host_handler(web_request_t* req, web_response_t* out, void* usr_data)
{
	const char *res = req->resource, *p, *q;
	char key[24], file[32];
	int plat;

	(void) usr_data;

	if (strcmp(res, "/") == 0 || strcmp(res, "/db") == 0 || strcmp(res, "/db/") == 0)
		return index_page(out);

	if (strncmp(res, "/db/", 4) != 0)
		return 0;

	// /db/<PLAT>/...
	p = res + 4;
	if ((q = strchr(p, '/')) == NULL || (plat = find_plat(p, q - p)) < 0)
		return 0;

	p = q + 1;
	if (strcmp(p, "games.txt") == 0)
		return games_txt(plat, out);

	// <TITLEID>/<file>
	if ((q = strchr(p, '/')) == NULL || (size_t)(q - p) >= sizeof(key) || strchr(q + 1, '/'))
		return 0;

	snprintf(key, sizeof(key), "%.*s", (int)(q - p), p);
	snprintf(file, sizeof(file), "%s", q + 1);

	if (strcmp(file, "saves.txt") == 0)
		return saves_txt(plat, key, out);

	// the title's icon: ICON0.PNG (PS3) or icon0.png (the others), from its first save that has one
	if (strcasecmp(file, "ICON0.PNG") == 0)
	{
		for (int i = 0; i < host.count; i++)
		{
			if (host.saves[i].plat != plat || strcmp(host.saves[i].key, key) != 0)
				continue;

			if (plat == HOST_PS3)
				return (asprintf(&out->data, "%sICON0.PNG", host.saves[i].path) > 0);

			if ((out->data = export_icon(&host.saves[i])) != NULL)
				return 1;
		}

		return 0;
	}

	// <n>.zip
	{
		char* end;
		long n = strtol(file, &end, 10);

		if (end == file || strcmp(end, ".zip") != 0 || n < 0 || n >= host.count ||
			host.saves[n].plat != plat || strcmp(host.saves[n].key, key) != 0)
			return 0;

		LOG("[LAN host] sending %s save '%s'", plat_names[plat], host.saves[n].dir_name);
		out->data = export_save(&host.saves[n]);
		return (out->data != NULL);
	}
}

/* --- discovery ----------------------------------------------------------- */

static void discovery_thread(void* arg)
{
	int fd = lan_disc_responder_open();

	(void) arg;
	if (fd < 0)
		LOG("[LAN host] discovery: can't bind UDP port %d", lan_disc_port());
	else
	{
		LOG("[LAN host] discovery: answering on UDP port %d", lan_disc_port());
		while (host.disc_run)
			if (lan_disc_responder_poll(fd, host.disc_info, 250) > 0)
				LOG("[LAN host] discovery: answered a probe");

		lan_disc_responder_close(fd);
	}

	sysThreadExit(0);
}

// What discovery replies say about this host. sys_name goes last: it may have spaces.
static void make_disc_info(const char* sys_name)
{
	char name[64], offers[32] = "";

	snprintf(name, sizeof(name), "%s", (sys_name && sys_name[0]) ? sys_name : "PS3");
	for (char* c = name; *c; c++)
		if (*c == '\r' || *c == '\n')
			*c = ' ';

	for (int p = 0; p < HOST_PLAT_COUNT; p++)
	{
		if (!host.per_plat[p])
			continue;
		if (offers[0])
			strcat(offers, ",");
		strcat(offers, plat_names[p]);
	}

	snprintf(host.disc_info, sizeof(host.disc_info), "plat=PS3 port=%d db=/db/ app=" APOLLO_VERSION " offers=%s name=%s",
		LAN_HOST_PORT, offers[0] ? offers : "-", name);
}

/* --- start / stop -------------------------------------------------------- */

int lan_host_start(const char* sys_name)
{
	sys_mutex_attr_t attr;

	mkdirs(LAN_HOST_WORK);
	clean_directory(LAN_HOST_WORK, "");
	clean_directory(LAN_HOST_TMP, ".zip");
	clean_directory(LAN_HOST_TMP, ".png");

	build_index();

	sysMutexAttrInitialize(attr);
	if (sysMutexCreate(&host.lock, &attr) != 0)
	{
		free_index();
		return 0;
	}

	host.zip_id = 0;
	host.open_card[0] = 0;

	if (!web_server_start(LAN_HOST_PORT, lan_host_handler, NULL))
	{
		sysMutexDestroy(host.lock);
		free_index();
		return 0;
	}

	make_disc_info(sys_name);
	apollo_discover_setup();
	host.disc_run = 1;
	if (sysThreadCreate(&host.disc_tid, discovery_thread, NULL, 1000, 16*1024, THREAD_JOINABLE, "lan_disc") != 0)
	{
		LOG("[LAN host] discovery thread not started: manual IP only");
		host.disc_run = 0;
	}

	return 1;
}

void lan_host_stop(void)
{
	u64 ret;

	if (host.disc_run)
	{
		host.disc_run = 0;
		sysThreadJoin(host.disc_tid, &ret);
	}

	web_server_stop();

	close_card();
	sysMutexDestroy(host.lock);

	clean_directory(LAN_HOST_WORK, "");
	clean_directory(LAN_HOST_TMP, ".zip");
	clean_directory(LAN_HOST_TMP, ".png");
	free_index();
}

int lan_host_count(int* ps3, int* ps2, int* ps1, int* dc)
{
	if (ps3) *ps3 = host.per_plat[HOST_PS3];
	if (ps2) *ps2 = host.per_plat[HOST_PS2];
	if (ps1) *ps1 = host.per_plat[HOST_PS1];
	if (dc)  *dc  = host.per_plat[HOST_DC];

	return host.count;
}

/* --- client -------------------------------------------------------------- */

int lan_find_hosts(const char* sys_name, lan_disc_host_t* hosts, int max_hosts)
{
	union net_ctl_info ip, mask;
	char info[LAN_DISC_INFO_LEN];

	memset(&ip, 0, sizeof(ip));
	memset(&mask, 0, sizeof(mask));
	if (netCtlGetInfo(NET_CTL_INFO_IP_ADDRESS, &ip) < 0 || !ip.ip_address[0])
		return -1;
	netCtlGetInfo(NET_CTL_INFO_NETMASK, &mask);

	snprintf(info, sizeof(info), "plat=PS3 app=" APOLLO_VERSION " wants=PS3,PS2,PS1,DC name=%s",
		(sys_name && sys_name[0]) ? sys_name : "PS3");

	LOG("[LAN client] searching from %s/%s", ip.ip_address, mask.netmask);
	apollo_discover_setup();
	return lan_disc_search(info, ip.ip_address, mask.netmask[0] ? mask.netmask : NULL, 3000, 1000, hosts, max_hosts);
}

int lan_host_url(const lan_disc_host_t* h, char* url, size_t len)
{
	char port[8] = "8080", db[64] = "/db/";

	lan_disc_get_field(h->info, "port", port, sizeof(port));
	lan_disc_get_field(h->info, "db", db, sizeof(db));

	return snprintf(url, len, "http://%s:%s%s%s", h->ip, port, (db[0] == '/') ? "" : "/", db) < (int) len;
}

int lan_local_ip(char* ip, size_t len)
{
	union net_ctl_info info;

	memset(&info, 0, sizeof(info));
	if (netCtlGetInfo(NET_CTL_INFO_IP_ADDRESS, &info) < 0 || !info.ip_address[0])
		return 0;

	snprintf(ip, len, "%s", info.ip_address);
	return 1;
}

int lan_host_url_ip(const char* ip, char* url, size_t len)
{
	unsigned int a, b, c, d;
	char extra;

	// four numbers, nothing after them but spaces
	if (sscanf(ip, "%u.%u.%u.%u %c", &a, &b, &c, &d, &extra) != 4 || a > 255 || b > 255 || c > 255 || d > 255)
		return 0;

	return snprintf(url, len, "http://%u.%u.%u.%u:%d/db/", a, b, c, d, LAN_HOST_PORT) < (int) len;
}
