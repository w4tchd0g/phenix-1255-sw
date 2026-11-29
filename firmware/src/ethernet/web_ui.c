/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Phenix-1255 contributors
 */

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <zephyr/kernel.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/socket.h>
#include <zephyr/app_version.h>

#include "board/board_io.h"
#include "board/hw_id.h"
#include "board/watchdog.h"
#include "config/config_store.h"
#include "control/control.h"
#include "ethernet/net_config.h"
#include "ethernet/web_ui.h"
#include "radio/gain_ctrl.h"
#include "radio/sx1255.h"
#include "stream/stream.h"
#include "update/fw_update.h"

LOG_MODULE_REGISTER(web_ui, LOG_LEVEL_INF);

#define WEB_STACK_SIZE 4096
#define WEB_PRIORITY   K_PRIO_PREEMPT(8)

#define REQ_MAX       2048
#define BODY_MAX      1024
#define PAGE_MAX      6144
#define RECV_TIMEOUT  5 /* s */
#define REBOOT_DELAY  K_MSEC(500)

static char req[REQ_MAX + 1];
/* Bytes in req and length of the request head including the empty line */
static size_t req_len;
static size_t head_len;
static char page[PAGE_MAX];
static size_t page_len;

static const char page_head[] =
	"<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
	"<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
	"<title>Phenix-1255</title><style>"
	"body{font-family:sans-serif;max-width:40em;margin:1em auto;padding:0 1em}"
	"table{border-collapse:collapse}td{padding:.2em .8em .2em 0}"
	"label{display:inline-block;width:9em}input,select{margin:.2em 0;width:12em}"
	".err{color:#b00}.ok{color:#070}</style></head><body><h1>Phenix-1255</h1>";

static const char page_tail[] =
	"<p><small>Hold SW2 during boot to restore the factory settings.</small></p>"
	"</body></html>";

static void out(const char *fmt, ...)
{
	va_list ap;
	int n;

	if (page_len >= sizeof(page)) {
		return;
	}

	va_start(ap, fmt);
	n = vsnprintf(&page[page_len], sizeof(page) - page_len, fmt, ap);
	va_end(ap);

	if (n > 0) {
		page_len = MIN(page_len + (size_t)n, sizeof(page) - 1U);
	}
}

static void send_all(int sock, const char *buf, size_t len)
{
	while (len > 0U) {
		ssize_t n = zsock_send(sock, buf, len, 0);

		if (n <= 0) {
			return;
		}
		buf += n;
		len -= (size_t)n;
	}
}

static void send_data(int sock, const char *status, const char *type, const char *data,
		      size_t len)
{
	char hdr[160];
	int n = snprintf(hdr, sizeof(hdr),
			 "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %u\r\n"
			 "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
			 status, type, (unsigned int)len);

	send_all(sock, hdr, (size_t)n);
	send_all(sock, data, len);
}

static void send_response(int sock, const char *status, const char *type)
{
	send_data(sock, status, type, page, page_len);
}

static void send_text(int sock, const char *status, const char *text)
{
	page_len = 0;
	out("%s\n", text);
	send_response(sock, status, "text/plain; charset=utf-8");
}

/*
 * Firmware update page, sent from flash. The script checks the MCUboot
 * magic, computes the CRC-32 for the device and posts the raw file; the
 * device streams it into slot 1 (handle_post_update()).
 */
static const char update_page[] =
	"<!DOCTYPE html><html><head><meta charset='utf-8'>\n"
	"<meta name='viewport' content='width=device-width,initial-scale=1'>\n"
	"<title>Phenix-1255 firmware update</title><style>\n"
	"body{font-family:sans-serif;max-width:40em;margin:1em auto;padding:0 1em}\n"
	"#drop{border:2px dashed #888;border-radius:.5em;padding:2em 1em;text-align:center;ma"
	"rgin:1em 0}\n"
	"#drop.over{background:#eef}progress{width:100%}.err{color:#b00}.ok{color:#070}\n"
	"</style></head><body><h1>Phenix-1255</h1><h2>Firmware update</h2>\n"
	"<p>Running firmware: <b id='cur'>-</b></p>\n"
	"<div id='drop'>Drop <code>zephyr.signed.bin</code> here<br><br>\n"
	"<input type='file' id='file' accept='.bin'></div>\n"
	"<progress id='bar' max='1' value='0' hidden></progress><p id='msg'></p>\n"
	"<p><small>The update is installed only after it is confirmed on the front panel of t"
	"he\n"
	"device, and only while no stream is running. If the new firmware does not start, the\n"
	"device returns to the previous one.</small></p>\n"
	"<p><a href='/'>Back to the status page</a></p><script>\n"
	"var T=[];for(var n=0;n<256;n++){var c=n;for(var k=0;k<8;k++)c=c&1?0xEDB88320^(c>>>1)"
	":c>>>1;T[n]=c>>>0}\n"
	"function crc(b){var c=-1;for(var i=0;i<b.length;i++)c=T[(c^b[i])&255]^(c>>>8);return"
	"(c^-1)>>>0}\n"
	"function $(i){return document.getElementById(i)}\n"
	"function say(t,e){var m=$('msg');m.textContent=t;m.className=e?'err':'ok'}\n"
	"function cur(){return fetch('/status.json',{cache:'no-store'}).then(function(r){retu"
	"rn r.json()})\n"
	".then(function(j){$('cur').textContent=j.firmware+', image '+j.firmware_image+(j.fir"
	"mware_confirmed?'':' (test image)');return j})}\n"
	"function poll(){fetch('/update/status',{cache:'no-store'}).then(function(r){return r"
	".json()})\n"
	".then(function(j){if(j.state=='confirm'){say('Firmware '+j.version+\n"
	"' received. Confirm it on the device: Right (Yes), then OK.');setTimeout(poll,500)}\n"
	"else if(j.state=='installing'){say('Installing '+j.version+\n"
	"'. The device restarts, please wait ...');setTimeout(back,5000)}\n"
	"else if(j.state=='rejected'){say(j.result==-116?'Not confirmed in time, update disca"
	"rded.':\n"
	"'Update rejected on the device.',1)}else{say('Update failed ('+j.result+').',1)}})\n"
	".catch(function(){setTimeout(poll,1000)})}\n"
	"var t0;function back(){if(!t0)t0=Date.now();cur().then(function(j){\n"
	"say('Device restarted, running firmware '+j.firmware+'.')}).catch(function(){\n"
	"if(Date.now()-t0<180000)setTimeout(back,2000);else say('The device did not come back"
	".',1)})}\n"
	"function send(f){f.arrayBuffer().then(function(a){var b=new Uint8Array(a);\n"
	"if(b.length<32||b[0]!=0x3d||b[1]!=0xb8||b[2]!=0xf3||b[3]!=0x96){\n"
	"say('Not an MCUboot image. Use zephyr.signed.bin from the build.',1);return}\n"
	"var x=new XMLHttpRequest();x.open('POST','/update?crc='+crc(b).toString(16));\n"
	"x.setRequestHeader('Content-Type','application/octet-stream');$('bar').hidden=false;\n"
	"x.upload.onprogress=function(e){$('bar').value=e.loaded/e.total};\n"
	"x.onload=function(){$('bar').hidden=true;if(x.status==200)poll();else say(x.response"
	"Text,1)};\n"
	"x.onerror=function(){$('bar').hidden=true;say('Upload failed.',1)};\n"
	"say('Uploading '+f.name+' ...');x.send(b)})}\n"
	"var d=$('drop');d.ondragover=function(e){e.preventDefault();d.className='over'};\n"
	"d.ondragleave=function(){d.className=''};d.ondrop=function(e){e.preventDefault();\n"
	"d.className='';if(e.dataTransfer.files.length)send(e.dataTransfer.files[0])};\n"
	"$('file').onchange=function(){if(this.files.length)send(this.files[0])};cur();\n"
	"</script></body></html>\n";

static void serial_string(char *buf, size_t len)
{
	uint8_t id[16];
	ssize_t n = hwinfo_get_device_id(id, sizeof(id));
	size_t pos = 0;

	for (ssize_t i = 0; i < n && pos + 2U < len; i++) {
		pos += snprintf(&buf[pos], len - pos, "%02x", id[i]);
	}
	buf[pos] = '\0';
}

static void render_status(void)
{
	struct stream_stats st;
	char addr[NET_IPV4_ADDR_LEN];
	char mac[18];
	char serial[33];
	char bits[HW_ID_BITS + 1];

	stream_get_stats(&st);
	net_config_get_address(addr, sizeof(addr));
	net_config_get_mac(mac, sizeof(mac));
	serial_string(serial, sizeof(serial));

	out("<h2>Status</h2><table>");
	out("<tr><td>Firmware</td><td>%s, image %s%s (<a href=\"/update\">update</a>)</td></tr>",
	    APP_VERSION_EXTENDED_STRING, fw_update_running_version(),
	    fw_update_image_confirmed() ? "" : ", test image");
	out("<tr><td>Serial</td><td>%s</td></tr>", serial);
	hw_id_bits_str(bits, sizeof(bits));
	out("<tr><td>Hardware</td><td>%s (HW_ID %s)</td></tr>", hw_id_name(), bits);
	if (config_store_get_link() != config_store_boot_link()) {
		out("<tr><td>Host link</td><td>%s (%s after reboot)</td></tr>",
		    config_store_link_str(config_store_boot_link()),
		    config_store_link_str(config_store_get_link()));
	} else {
		out("<tr><td>Host link</td><td>%s</td></tr>",
		    config_store_link_str(config_store_boot_link()));
	}
	out("<tr><td>Host session</td><td>%s</td></tr>",
	    control_session_active() ? "connected" : "none");
	out("<tr><td>Address</td><td>%s (%s)</td></tr>", addr[0] ? addr : "-",
	    net_config_get_mode());
	out("<tr><td>MAC</td><td>%s</td></tr>", mac);
	out("<tr><td>SX1255</td><td>%s</td></tr>", sx1255_is_ready() ? "ready" : "not ready");
	out("<tr><td>Streaming</td><td>%s%s, %u S/s</td></tr>", st.running ? "running" : "stopped",
	    st.tx_enabled ? ", TX on" : "", sx1255_get_sample_rate());
	out("<tr><td>RX gain</td><td>%s: LNA %d dB, PGA %d dB</td></tr>",
	    gain_ctrl_is_manual(SX1255_RX) ? "manual" : "host", sx1255_get_gain(SX1255_GAIN_LNA),
	    sx1255_get_gain(SX1255_GAIN_PGA));
	out("<tr><td>TX gain</td><td>%s: DAC %d dB, MIXER %d dB</td></tr>",
	    gain_ctrl_is_manual(SX1255_TX) ? "manual" : "host", sx1255_get_gain(SX1255_GAIN_DAC),
	    sx1255_get_gain(SX1255_GAIN_MIXER));
	out("<tr><td>PA</td><td>%s</td></tr>", board_pa_is_enabled() ? "on" : "off");
	out("<tr><td>Last reset</td><td>%s</td></tr>", watchdog_reset_cause());
	out("</table>");
}

static void render_form(const struct phenix_net_cfg *cfg, enum phenix_host_link link,
			const char *msg, bool error)
{
	bool usb = (link == PHENIX_LINK_USB);

	char ip[PHENIX_IPV4_STR_LEN], mask[PHENIX_IPV4_STR_LEN];
	char gw[PHENIX_IPV4_STR_LEN], dns[PHENIX_IPV4_STR_LEN];

	config_store_format_ipv4(cfg->ip, ip, sizeof(ip));
	config_store_format_ipv4(cfg->netmask, mask, sizeof(mask));
	config_store_format_ipv4(cfg->gateway, gw, sizeof(gw));
	config_store_format_ipv4(cfg->dns, dns, sizeof(dns));

	out("<h2>Configuration</h2>");
	if (msg != NULL) {
		out("<p class=\"%s\">%s</p>", error ? "err" : "ok", msg);
	}
	out("<form method=\"post\" action=\"/config\">");
	out("<label>Host link</label><select name=\"link\">"
	    "<option value=\"usb\"%s>HS USB</option>"
	    "<option value=\"ethernet\"%s>Ethernet</option></select><br>",
	    usb ? " selected" : "", usb ? "" : " selected");
	out("<p><small>Control channel and sample stream; the web interface is "
	    "available with both.</small></p>");
	out("<label>DHCP</label><select name=\"dhcp\">"
	    "<option value=\"on\"%s>on</option><option value=\"off\"%s>off</option>"
	    "</select><br>",
	    cfg->dhcp ? " selected" : "", cfg->dhcp ? "" : " selected");
	out("<p><small>Static settings are used when DHCP is off. Without a DHCP lease "
	    "within 30 s the device uses 192.168.2.10/24.</small></p>");
	out("<label>IP address</label><input name=\"ip\" value=\"%s\"><br>", ip);
	out("<label>Netmask</label><input name=\"netmask\" value=\"%s\"><br>", mask);
	out("<label>Gateway</label><input name=\"gateway\" value=\"%s\"><br>", gw);
	out("<label>DNS server</label><input name=\"dns\" value=\"%s\"><br>", dns);
	out("<label>Control port (TCP)</label><input name=\"ctrl_port\" value=\"%u\"><br>",
	    cfg->ctrl_port);
	out("<label>Sample port (UDP)</label><input name=\"sample_port\" value=\"%u\"><br>",
	    cfg->sample_port);
	out("<p><input type=\"submit\" value=\"Save and reboot\"></p></form>");
}

static void render_page(const struct phenix_net_cfg *cfg, enum phenix_host_link link,
			const char *msg, bool error)
{
	page_len = 0;
	out("%s", page_head);
	render_status();
	render_form(cfg, link, msg, error);
	out("%s", page_tail);
}

static void render_json(void)
{
	struct stream_stats st;
	char addr[NET_IPV4_ADDR_LEN];
	char serial[33];

	stream_get_stats(&st);
	net_config_get_address(addr, sizeof(addr));
	serial_string(serial, sizeof(serial));

	page_len = 0;
	out("{\"firmware\":\"%s\",\"firmware_image\":\"%s\",\"firmware_confirmed\":%s,"
	    "\"serial\":\"%s\",\"hardware\":\"%s\",\"hw_id\":%d,"
	    "\"host_link\":\"%s\",\"host_link_saved\":\"%s\","
	    "\"session\":%s,\"address\":\"%s\",\"address_mode\":\"%s\","
	    "\"sx1255_ready\":%s,\"streaming\":%s,\"tx_enabled\":%s,\"pa\":%s,"
	    "\"rx_gain_mode\":\"%s\",\"tx_gain_mode\":\"%s\","
	    "\"lna\":%d,\"pga\":%d,\"dac\":%d,\"mixer\":%d,"
	    "\"sample_rate\":%u,\"counter\":%llu,\"tx_late\":%u,\"tx_early\":%u,"
	    "\"fifo_errors\":%u,\"last_reset\":\"%s\"}\n",
	    APP_VERSION_EXTENDED_STRING, fw_update_running_version(),
	    fw_update_image_confirmed() ? "true" : "false", serial,
	    hw_id_name(), hw_id_get(),
	    (config_store_boot_link() == PHENIX_LINK_USB) ? "usb" : "ethernet",
	    (config_store_get_link() == PHENIX_LINK_USB) ? "usb" : "ethernet",
	    control_session_active() ? "true" : "false", addr, net_config_get_mode(),
	    sx1255_is_ready() ? "true" : "false", st.running ? "true" : "false",
	    st.tx_enabled ? "true" : "false", board_pa_is_enabled() ? "true" : "false",
	    gain_ctrl_is_manual(SX1255_RX) ? "manual" : "host",
	    gain_ctrl_is_manual(SX1255_TX) ? "manual" : "host", sx1255_get_gain(SX1255_GAIN_LNA),
	    sx1255_get_gain(SX1255_GAIN_PGA), sx1255_get_gain(SX1255_GAIN_DAC),
	    sx1255_get_gain(SX1255_GAIN_MIXER), sx1255_get_sample_rate(), st.counter, st.tx_late,
	    st.tx_early,
	    st.rx_fifo_errors + st.tx_fifo_errors, watchdog_reset_cause());
}

/* Decode an application/x-www-form-urlencoded value in place */
static void url_decode(char *s)
{
	char *d = s;

	while (*s != '\0') {
		if (*s == '+') {
			*d++ = ' ';
			s++;
		} else if (*s == '%' && isxdigit((unsigned char)s[1]) &&
			   isxdigit((unsigned char)s[2])) {
			char hex[3] = {s[1], s[2], '\0'};

			*d++ = (char)strtoul(hex, NULL, 16);
			s += 3;
		} else {
			*d++ = *s++;
		}
	}
	*d = '\0';
}

static int parse_port(const char *s, uint16_t *port)
{
	char *end;
	unsigned long v = strtoul(s, &end, 10);

	if (*s == '\0' || *end != '\0' || v == 0UL || v > 65535UL) {
		return -EINVAL;
	}
	*port = (uint16_t)v;

	return 0;
}

/* Apply one form field; returns an error text or NULL */
static const char *apply_field(struct phenix_net_cfg *cfg, enum phenix_host_link *link,
			       const char *key, const char *val)
{
	if (strcmp(key, "link") == 0) {
		if (strcmp(val, "usb") == 0) {
			*link = PHENIX_LINK_USB;
		} else if (strcmp(val, "ethernet") == 0) {
			*link = PHENIX_LINK_ETHERNET;
		} else {
			return "Invalid host link";
		}
	} else if (strcmp(key, "dhcp") == 0) {
		if (strcmp(val, "on") == 0) {
			cfg->dhcp = true;
		} else if (strcmp(val, "off") == 0) {
			cfg->dhcp = false;
		} else {
			return "Invalid DHCP setting";
		}
	} else if (strcmp(key, "ip") == 0) {
		if (config_store_parse_ipv4(val, cfg->ip) < 0) {
			return "Invalid IP address";
		}
	} else if (strcmp(key, "netmask") == 0) {
		if (config_store_parse_ipv4(val, cfg->netmask) < 0) {
			return "Invalid netmask";
		}
	} else if (strcmp(key, "gateway") == 0) {
		if (config_store_parse_ipv4(val[0] ? val : "0.0.0.0", cfg->gateway) < 0) {
			return "Invalid gateway";
		}
	} else if (strcmp(key, "dns") == 0) {
		if (config_store_parse_ipv4(val[0] ? val : "0.0.0.0", cfg->dns) < 0) {
			return "Invalid DNS server";
		}
	} else if (strcmp(key, "ctrl_port") == 0) {
		if (parse_port(val, &cfg->ctrl_port) < 0) {
			return "Invalid control port";
		}
	} else if (strcmp(key, "sample_port") == 0) {
		if (parse_port(val, &cfg->sample_port) < 0) {
			return "Invalid sample port";
		}
	}

	return NULL;
}

static const char *parse_form(char *body, struct phenix_net_cfg *cfg,
			      enum phenix_host_link *link)
{
	char *save = NULL;

	for (char *pair = strtok_r(body, "&", &save); pair != NULL;
	     pair = strtok_r(NULL, "&", &save)) {
		char *eq = strchr(pair, '=');
		const char *err;

		if (eq == NULL) {
			continue;
		}
		*eq = '\0';
		url_decode(pair);
		url_decode(eq + 1);

		err = apply_field(cfg, link, pair, eq + 1);
		if (err != NULL) {
			return err;
		}
	}

	return config_store_validate(cfg);
}

static void reboot_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	LOG_WRN("Rebooting to apply the new configuration");
	control_reboot(false);
}

static K_WORK_DELAYABLE_DEFINE(reboot_work, reboot_work_handler);

static void handle_post_config(int sock, char *body)
{
	struct phenix_net_cfg cfg;
	enum phenix_host_link link = config_store_get_link();
	const char *err;
	char msg[200];
	int ret;

	config_store_get_net(&cfg);
	err = parse_form(body, &cfg, &link);
	if (err != NULL) {
		snprintf(msg, sizeof(msg), "Not saved: %s.", err);
		render_page(&cfg, link, msg, true);
		send_response(sock, "400 Bad Request", "text/html; charset=utf-8");
		return;
	}

	/*
	 * Flash writes are refused while a stream runs; the reboot ends the
	 * session anyway. Ends it also when saving fails below.
	 */
	control_shutdown();

	ret = config_store_set_net(&cfg);
	/* Avoids a flash write when only the network settings changed */
	if (ret == 0 && link != config_store_get_link()) {
		ret = config_store_set_link(link);
	}
	if (ret < 0) {
		render_page(&cfg, link, "Saving failed.", true);
		send_response(sock, "500 Internal Server Error", "text/html; charset=utf-8");
		return;
	}

	if (cfg.dhcp) {
		snprintf(msg, sizeof(msg),
			 "Saved. Rebooting with DHCP and host link %s; reconnect via "
			 "<a href=\"http://%s.local/\">%s.local</a>.",
			 config_store_link_str(link), PHX_MDNS_HOSTNAME, PHX_MDNS_HOSTNAME);
	} else {
		char ip[PHENIX_IPV4_STR_LEN];

		config_store_format_ipv4(cfg.ip, ip, sizeof(ip));
		snprintf(msg, sizeof(msg),
			 "Saved. Rebooting with host link %s; reconnect via "
			 "<a href=\"http://%s/\">%s</a>.",
			 config_store_link_str(link), ip, ip);
	}

	page_len = 0;
	out("%s<p class=\"ok\">%s</p>%s", page_head, msg, page_tail);
	send_response(sock, "200 OK", "text/html; charset=utf-8");

	LOG_INF("Configuration saved via web interface");
	k_work_reschedule(&reboot_work, REBOOT_DELAY);
}

/*
 * Copy the value of a request header (name case-insensitive, surrounding
 * blanks removed) into out. A value longer than out is truncated, which
 * cannot match any of the short values compared against. Returns false if
 * the header is absent. Needs a complete request head in req.
 */
static bool get_header(const char *name, char *out, size_t len)
{
	const char *end = strstr(req, "\r\n\r\n");
	size_t name_len = strlen(name);

	/* Header lines follow the request line */
	for (const char *line = strstr(req, "\r\n"); line != NULL && line < end;
	     line = strstr(line, "\r\n")) {
		const char *val;
		size_t n;

		line += 2;
		if (strncasecmp(line, name, name_len) != 0 || line[name_len] != ':') {
			continue;
		}

		val = &line[name_len + 1];
		while (*val == ' ' || *val == '\t') {
			val++;
		}
		/* The head ends with an empty line, so every header line has a CRLF */
		n = (size_t)(strstr(val, "\r\n") - val);
		while (n > 0U && (val[n - 1U] == ' ' || val[n - 1U] == '\t')) {
			n--;
		}
		n = MIN(n, len - 1U);
		memcpy(out, val, n);
		out[n] = '\0';
		return true;
	}

	return false;
}

/* Read the request head into req; bytes of the body may follow it */
static int read_head(int sock)
{
	char *end = NULL;

	req_len = 0;
	while (end == NULL) {
		ssize_t n;

		if (req_len >= REQ_MAX) {
			return -E2BIG;
		}
		n = zsock_recv(sock, &req[req_len], REQ_MAX - req_len, 0);
		if (n <= 0) {
			return -EIO;
		}
		req_len += (size_t)n;
		req[req_len] = '\0';
		end = strstr(req, "\r\n\r\n");
	}

	head_len = (size_t)(end - req) + 4U;

	return 0;
}

static size_t content_length(void)
{
	char val[16];

	return get_header("Content-Length", val, sizeof(val)) ? strtoul(val, NULL, 10) : 0U;
}

/* Read the rest of a short body (forms) behind the head */
static int read_body(int sock, char **body_out, size_t *body_len)
{
	size_t len = content_length();

	/* Head and body share req: a long head leaves less room for the body */
	if (len > BODY_MAX || head_len + len > REQ_MAX) {
		return -E2BIG;
	}

	while (req_len < head_len + len) {
		ssize_t n = zsock_recv(sock, &req[req_len], head_len + len - req_len, 0);

		if (n <= 0) {
			return -EIO;
		}
		req_len += (size_t)n;
	}
	req[head_len + len] = '\0';

	*body_out = &req[head_len];
	*body_len = len;

	return 0;
}

/*
 * Host names of this device: its current IPv4 address and the mDNS name,
 * each optionally with the HTTP port. len is the length of host to compare.
 */
static bool own_host(const char *host, size_t len)
{
	static const char mdns[] = PHX_MDNS_HOSTNAME ".local";
	char port[8];
	char addr[NET_IPV4_ADDR_LEN];
	size_t port_len = (size_t)snprintf(port, sizeof(port), ":%u", PHENIX_HTTP_PORT);

	if (len > port_len && strncmp(&host[len - port_len], port, port_len) == 0) {
		len -= port_len;
	}

	net_config_get_address(addr, sizeof(addr));
	if (addr[0] != '\0' && len == strlen(addr) && strncmp(host, addr, len) == 0) {
		return true;
	}

	return len == strlen(mdns) && strncasecmp(host, mdns, len) == 0;
}

/* Origin ("http://host") or Referer ("http://host/path") pointing to this device */
static bool own_origin(const char *origin)
{
	static const char scheme[] = "http://";
	const char *host = origin;

	if (strncasecmp(origin, scheme, sizeof(scheme) - 1U) != 0) {
		return false;
	}
	host += sizeof(scheme) - 1U;

	return own_host(host, strcspn(host, "/?#"));
}

/*
 * Protection of POST against cross-site requests: a page from another site
 * opened in a browser on the same network can submit a form to the device.
 * Browsers send Origin (or at least Referer) with such a POST, which must
 * name this device. Host must name it as well, so that a foreign host name
 * resolved to the device address (DNS rebinding) does not count as same
 * origin. Clients without Origin and Referer (curl) are not browsers and
 * are accepted. Returns NULL or the reason for the rejection.
 */
static const char *check_post_origin(void)
{
	char val[96];

	if (!get_header("Host", val, sizeof(val)) || !own_host(val, strlen(val))) {
		return "unknown host name";
	}
	if (get_header("Origin", val, sizeof(val))) {
		return own_origin(val) ? NULL : "request from another site";
	}
	if (get_header("Referer", val, sizeof(val))) {
		return own_origin(val) ? NULL : "request from another site";
	}

	return NULL;
}

static void render_update_json(void)
{
	struct fw_update_info fi;

	fw_update_get_info(&fi);
	page_len = 0;
	out("{\"state\":\"%s\",\"version\":\"%s\",\"size\":%u,\"received\":%u,"
	    "\"result\":%d,\"confirmed\":%s,\"max_size\":%u}\n",
	    fw_update_state_str(fi.state), fi.version, fi.size, fi.received, fi.result,
	    fw_update_image_confirmed() ? "true" : "false", fw_update_max_size());
}

static void update_error(int sock, int err)
{
	switch (err) {
	case -EINVAL:
		send_text(sock, "400 Bad Request",
			  "Not a complete MCUboot image. Use zephyr.signed.bin from the build.");
		break;
	case -EBADMSG:
		send_text(sock, "400 Bad Request", "Checksum mismatch, the update was discarded.");
		break;
	case -EBUSY:
		send_text(sock, "409 Conflict",
			  "Not possible now: a stream is running or another update is in "
			  "progress.");
		break;
	case -EFBIG:
		send_text(sock, "413 Payload Too Large",
			  "The image does not fit into the update slot.");
		break;
	default:
		page_len = 0;
		out("Writing the update failed (%d).\n", err);
		send_response(sock, "500 Internal Server Error", "text/plain; charset=utf-8");
		break;
	}
}

/*
 * POST /update?crc=<hex>: the raw image file as body. It is written in
 * blocks of up to REQ_MAX bytes, reusing the request buffer; the first
 * block holds the complete image header.
 */
static void handle_post_update(int sock)
{
	const char *line_end = strstr(req, "\r\n");
	const char *q = strstr(req, "?crc=");
	size_t total = content_length();
	size_t have;
	size_t done = 0;
	uint32_t crc;
	char *end;
	int ret;

	if (q == NULL || q > line_end) {
		send_text(sock, "400 Bad Request", "Missing crc parameter.");
		return;
	}
	crc = (uint32_t)strtoul(q + 5, &end, 16);
	if (end == q + 5) {
		send_text(sock, "400 Bad Request", "Invalid crc parameter.");
		return;
	}

	ret = fw_update_begin(FW_UPDATE_SRC_WEB, (uint32_t)total, crc);
	if (ret < 0) {
		update_error(sock, ret);
		return;
	}

	/* Body bytes that arrived together with the head */
	have = MIN(req_len - head_len, total);
	memmove(req, &req[head_len], have);

	while (ret == 0 && done < total) {
		while (have < REQ_MAX && done + have < total) {
			ssize_t n = zsock_recv(sock, &req[have],
					       MIN(REQ_MAX - have, total - done - have), 0);

			if (n <= 0) {
				LOG_WRN("Firmware upload aborted by the browser");
				fw_update_abort(FW_UPDATE_SRC_WEB);
				return;
			}
			have += (size_t)n;
		}
		ret = fw_update_write(FW_UPDATE_SRC_WEB, (uint32_t)done, (const uint8_t *)req,
				      have);
		done += have;
		have = 0;
	}
	if (ret == 0) {
		ret = fw_update_finish(FW_UPDATE_SRC_WEB);
	}
	if (ret < 0) {
		update_error(sock, ret);
		return;
	}

	render_update_json();
	send_response(sock, "200 OK", "application/json");
}

static void handle_client(int sock)
{
	struct phenix_net_cfg cfg;
	char *body;
	size_t body_len;

	if (read_head(sock) < 0) {
		send_text(sock, "400 Bad Request", "Bad request");
		return;
	}

	/* A browser reached a freshly installed image: it can receive the next update */
	fw_update_image_ok();

	/* The body of an update is streamed to the flash, not read into req */
	if (strncmp(req, "POST /update?", 13) == 0 || strncmp(req, "POST /update ", 13) == 0) {
		const char *reject = check_post_origin();

		if (reject != NULL) {
			char msg[160];

			LOG_WRN("Firmware upload rejected: %s", reject);
			snprintf(msg, sizeof(msg),
				 "Rejected: %s. Open the web interface via its IP address or "
				 "%s.local.",
				 reject, PHX_MDNS_HOSTNAME);
			send_text(sock, "403 Forbidden", msg);
		} else {
			handle_post_update(sock);
		}
		return;
	}

	if (read_body(sock, &body, &body_len) < 0) {
		send_text(sock, "400 Bad Request", "Bad request");
		return;
	}

	if (strncmp(req, "GET /update ", 12) == 0) {
		send_data(sock, "200 OK", "text/html; charset=utf-8", update_page,
			  sizeof(update_page) - 1U);
	} else if (strncmp(req, "GET /update/status ", 19) == 0) {
		render_update_json();
		send_response(sock, "200 OK", "application/json");
	} else if (strncmp(req, "GET / ", 6) == 0 || strncmp(req, "GET /index.html ", 16) == 0) {
		config_store_get_net(&cfg);
		render_page(&cfg, config_store_get_link(), NULL, false);
		send_response(sock, "200 OK", "text/html; charset=utf-8");
	} else if (strncmp(req, "GET /status.json ", 17) == 0) {
		render_json();
		send_response(sock, "200 OK", "application/json");
	} else if (strncmp(req, "POST /config ", 13) == 0) {
		const char *reject = check_post_origin();

		if (reject != NULL) {
			char msg[160];

			LOG_WRN("Configuration change rejected: %s", reject);
			snprintf(msg, sizeof(msg),
				 "Not saved: %s. Open the web interface via its IP address or "
				 "%s.local.",
				 reject, PHX_MDNS_HOSTNAME);
			config_store_get_net(&cfg);
			render_page(&cfg, config_store_get_link(), msg, true);
			send_response(sock, "403 Forbidden", "text/html; charset=utf-8");
		} else {
			handle_post_config(sock, body);
		}
	} else {
		page_len = 0;
		out("Not found\n");
		send_response(sock, "404 Not Found", "text/plain");
	}
}

static void web_thread(void *p1, void *p2, void *p3)
{
	struct net_sockaddr_in addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(PHENIX_HTTP_PORT),
		.sin_addr = {.s_addr = NET_INADDR_ANY},
	};
	int listen_sock;
	int one = 1;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	listen_sock = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	if (listen_sock < 0) {
		LOG_ERR("HTTP socket failed (%d)", errno);
		return;
	}
	zsock_setsockopt(listen_sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_REUSEADDR, &one, sizeof(one));

	if (zsock_bind(listen_sock, (struct net_sockaddr *)&addr, sizeof(addr)) < 0 ||
	    zsock_listen(listen_sock, 2) < 0) {
		LOG_ERR("HTTP bind/listen failed (%d)", errno);
		zsock_close(listen_sock);
		return;
	}
	LOG_INF("Web interface on TCP port %u", PHENIX_HTTP_PORT);

	while (true) {
		struct zsock_timeval tv = {.tv_sec = RECV_TIMEOUT};
		int sock = zsock_accept(listen_sock, NULL, NULL);

		if (sock < 0) {
			k_msleep(100);
			continue;
		}

		zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &tv, sizeof(tv));
		handle_client(sock);
		zsock_close(sock);
	}
}

K_THREAD_DEFINE(web_tid, WEB_STACK_SIZE, web_thread, NULL, NULL, NULL, WEB_PRIORITY, 0,
		K_TICKS_FOREVER);

int web_ui_start(void)
{
	k_thread_start(web_tid);

	return 0;
}
