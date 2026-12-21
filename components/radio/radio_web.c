/*
 * radio_web - small control page for the standalone radio
 *
 *   GET  /            the page
 *   GET  /api/status  {"state":..,"station":n,"volume":n,"external":"none|playing|paused","stations":[..]}
 *   POST /api/cmd?action=play|stop|toggle|next|prev|station|volume[&value=n]
 *   POST /api/custom   body: name=..&url=..  (form encoded; empty url removes the own stream)
 *   GET  /settings     schedule, nightly restart, time zone
 *   GET  /api/settings {"time","synced","tz","reboot","schedule":[{days,start,stop,station}],"stations"}
 *   POST /api/settings body: schedule=..&reboot=0|1&tz=..
 *
 *   The station search on the page runs in the browser against api.radio-browser.info;
 *   the radio itself only receives the chosen URL through /api/custom.
 *
 * The page is announced over mDNS as _retroradio._tcp (TXT: id, name, api) so Home
 * Assistant (custom integration "retro_radio") discovers the radio without an IP address.
 *
 * Runs as its own esp_http_server instance (default port 8080) so the squeezelite-esp32
 * web UI and Spotify ZeroConf on port 80 are untouched. Commands are queued to the radio
 * task, never executed on the HTTP task.
 */

#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_http_server.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "mdns.h"
#include "lwip/sockets.h"
#include "platform_config.h"
#include "radio_internal.h"

static const char *TAG = "radio_web";
static httpd_handle_t server;
static int radio_port;
int radio_setup_port = 80;               /* port of the squeezelite-esp32 setup UI (NVS http_port) */
static uint32_t ap_ip;                   /* soft-AP address, for the captive portal */
static char dev_id[13], dev_name[64];    /* identity for mDNS and Home Assistant */
static esp_timer_handle_t mdns_timer;

/* stable identity: WiFi MAC as id, host_name (or squeezelite's default) as name */
static void identity_init(void) {
	if (dev_id[0]) return;
	uint8_t mac[6] = { 0 };
	esp_read_mac(mac, ESP_MAC_WIFI_STA);
	snprintf(dev_id, sizeof(dev_id), "%02x%02x%02x%02x%02x%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
	char *host = config_alloc_get(NVS_TYPE_STR, "host_name");
	if (host && *host) strlcpy(dev_name, host, sizeof(dev_name));
	else snprintf(dev_name, sizeof(dev_name), "retro-radio-%02x%02x", mac[4], mac[5]);
	free(host);
}

const char *radio_device_id(void) { identity_init(); return dev_id; }
const char *radio_device_name(void) { identity_init(); return dev_name; }

/* squeezelite-esp32 starts mDNS only once the network is up, so keep trying until the
 * service registers; mDNS is never stopped afterwards (an IP change reboots the device) */
static void mdns_announce(void *arg) {
	mdns_txt_item_t txt[] = {
		{ "id", dev_id },
		{ "name", dev_name },
		{ "api", "1" },
	};
	esp_err_t err = mdns_service_add(dev_name, "_retroradio", "_tcp", radio_port, txt, sizeof(txt) / sizeof(txt[0]));
	if (err == ESP_OK) {
		ESP_LOGI(TAG, "announced as %s (_retroradio._tcp, port %d)", dev_name, radio_port);
	} else {
		esp_timer_start_once(mdns_timer, 2 * 1000 * 1000);
	}
}

static const char page[] =
"<!DOCTYPE html><html lang=\"en\"><head><meta charset=\"utf-8\">"
"<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
"<title>Radio</title><style>"
":root{--bg:#f4f1ea;--fg:#2b2622;--card:#fffdf8;--accent:#b5562c;--muted:#8a8178;--line:#e2dccf}"
"@media(prefers-color-scheme:dark){:root{--bg:#1c1a18;--fg:#eee7dc;--card:#26231f;--accent:#e07b4a;--muted:#9c9287;--line:#3a352f}}"
"*{box-sizing:border-box}body{margin:0;font-family:system-ui,-apple-system,Segoe UI,Roboto,sans-serif;background:var(--bg);color:var(--fg);"
"display:flex;justify-content:center;padding:24px 16px}"
"main{width:100%;max-width:420px}h1{font-size:1.1rem;font-weight:600;letter-spacing:.08em;text-transform:uppercase;color:var(--muted);margin:0 0 16px}"
".card{background:var(--card);border:1px solid var(--line);border-radius:16px;padding:20px;margin-bottom:16px}"
"#now{font-size:1.6rem;font-weight:650;margin:2px 0 4px}#state{color:var(--muted);font-size:.95rem;min-height:1.2em}"
"#play{width:100%;margin-top:16px;padding:14px;font-size:1.05rem;font-weight:600;border:0;border-radius:12px;background:var(--accent);color:#fff;cursor:pointer}"
".st{display:block;width:100%;text-align:left;padding:14px 16px;margin:0 0 8px;font-size:1rem;border:1px solid var(--line);border-radius:12px;"
"background:transparent;color:var(--fg);cursor:pointer}.st.on{border-color:var(--accent);color:var(--accent);font-weight:600}"
"label{display:flex;justify-content:space-between;color:var(--muted);font-size:.9rem;margin-bottom:10px}"
"input[type=range]{width:100%;accent-color:var(--accent);height:28px}"
"#note{color:var(--muted);font-size:.85rem;margin-top:8px;min-height:1em}"
"input[type=text],input[type=url],input[type=search]{width:100%;padding:12px;margin:0 0 8px;font-size:1rem;border:1px solid var(--line);border-radius:10px;background:transparent;color:var(--fg)}"
".row{display:flex;gap:8px}.row button{flex:1;padding:12px;font-size:1rem;border-radius:10px;cursor:pointer;border:1px solid var(--line);background:transparent;color:var(--fg)}"
".row button.pri{background:var(--accent);border-color:var(--accent);color:#fff;font-weight:600}#cmsg{color:var(--muted);font-size:.85rem;min-height:1em;margin-top:8px}"
".res{padding:10px 14px;margin-bottom:6px}.res b{display:block;font-weight:600}.res small{display:block;color:var(--muted);font-size:.8rem;margin-top:2px}"
"#res{margin-bottom:8px}.or{color:var(--muted);font-size:.85rem;margin:4px 0 8px}"
"</style></head><body><main><h1>Radio</h1>"
"<div class=\"card\"><div id=\"now\">&nbsp;</div><div id=\"state\"></div>"
"<button id=\"play\">&nbsp;</button></div>"
"<div class=\"card\"><label><span>Volume</span><span id=\"vv\"></span></label>"
"<input id=\"vol\" type=\"range\" min=\"0\" max=\"100\"><div id=\"note\"></div></div>"
"<div class=\"card\" id=\"list\"></div>"
"<div class=\"card\"><label><span>Own stream</span></label>"
"<div class=\"row\"><input id=\"q\" type=\"search\" placeholder=\"Search station, e.g. Radio 538\" style=\"margin:0\"><button id=\"qb\" style=\"flex:0 0 auto;padding:12px 16px\">Search</button></div>"
"<div id=\"res\" style=\"margin-top:8px\"></div>"
"<div class=\"or\">Or enter a stream yourself:</div>"
"<input id=\"cname\" type=\"text\" maxlength=\"30\" placeholder=\"Name\">"
"<input id=\"curl\" type=\"url\" placeholder=\"http://...\">"
"<div class=\"row\"><button class=\"pri\" id=\"csave\">Save &amp; play</button><button id=\"cdel\">Remove</button></div>"
"<div id=\"cmsg\"></div></div>"
"<p style=\"text-align:center;color:var(--muted)\"><a style=\"color:var(--muted)\" href=\"/settings\">Schedule</a> &middot; "
"<a id=\"setup\" style=\"color:var(--muted)\" href=\"#\">Device settings</a></p>"
"<p id=\"ver\" style=\"text-align:center;color:var(--muted);font-size:.8rem;margin-top:-6px\"></p></main><script>"
"const $=id=>document.getElementById(id);let S=null,drag=false,t=null;"
"async function cmd(a,v){try{const r=await fetch('/api/cmd?action='+a+(v!==undefined?'&value='+v:''),{method:'POST'});"
"if(r.ok)show(await r.json())}catch(e){}}"
"function show(s){S=s;const names=s.stations;"
"$('now').textContent=names[s.station]||'';"
"const ext=s.external!=='none';"
"const txt={playing:'Playing',tuning:'Tuning in\\u2026',retrying:'Connection lost, retrying\\u2026',stopped:'Stopped',external:'Stopped'}[s.state]||s.state;"
"$('state').textContent=ext?(s.external==='playing'?'Spotify / Bluetooth / AirPlay is playing':'Spotify / Bluetooth / AirPlay paused'):txt;"
"const on=['playing','tuning','retrying'].includes(s.state);"
"$('play').textContent=on?'Stop':'Play radio';"
"if(!drag){$('vol').value=s.volume;$('vv').textContent=s.volume}"
"$('note').textContent=ext&&s.external==='playing'?'Volume for Spotify / Bluetooth is set on the phone':'';"
"const l=$('list');if(l.dataset.k!==names.join('|')){l.dataset.k=names.join('|');l.innerHTML='';names.forEach((n,i)=>{const b=document.createElement('button');"
"b.className='st';b.textContent=n;b.onclick=()=>cmd('station',i);l.appendChild(b)})}"
"[...l.children].forEach((b,i)=>b.classList.toggle('on',i===s.station));"
"$('cdel').style.display=s.custom>=0?'':'none';"
"if(s.version)$('ver').textContent='Firmware '+s.version;"
"if(s.setup_port)$('setup').href=location.protocol+'//'+location.hostname+(s.setup_port==80?'':':'+s.setup_port)+'/';"
"if(!filled&&s.custom!==undefined){filled=true;if(s.custom>=0){$('cname').value=names[s.custom];$('curl').value=s.custom_url}}}"
"let filled=false;async function custom(u){const n=$('cname').value.replace(/[|;]/g,' ').trim();"
"const b='name='+encodeURIComponent(n)+'&url='+encodeURIComponent(u);"
"try{const r=await fetch('/api/custom',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:b});"
"if(r.ok){$('cmsg').textContent=u?'Saved, tuning in\\u2026':'Removed';show(await r.json())}else $('cmsg').textContent=await r.text()}catch(e){}}"
"$('csave').onclick=()=>{const u=$('curl').value.trim();if(!/^https?:\\/\\//i.test(u)){$('cmsg').textContent='Enter a URL starting with http://';return}custom(u)};"
"$('cdel').onclick=()=>{$('cname').value='';$('curl').value='';custom('')};"
"const RB=['all','de1','fi1','de2'],OK=/^(MP3|AAC|AAC\\+|OGG|FLAC|OPUS)$/i;"
"async function rbq(q){for(const h of RB){try{const ac=new AbortController(),tm=setTimeout(()=>ac.abort(),6000);"
"const r=await fetch('https://'+h+'.api.radio-browser.info/json/stations/search?limit=40&hidebroken=true&order=clickcount&reverse=true&name='+encodeURIComponent(q),{signal:ac.signal});"
"clearTimeout(tm);if(r.ok)return{h,d:await r.json()}}catch(e){}}return null}"
"async function search(){const q=$('q').value.trim(),o=$('res');o.innerHTML='';if(q.length<2)return;"
"$('cmsg').textContent='Searching…';const r=await rbq(q);$('cmsg').textContent='';"
"if(!r){$('cmsg').textContent='Station search not reachable, enter the stream below';return}"
"const l=r.d.filter(x=>!x.hls&&OK.test(x.codec)&&(x.url_resolved||x.url).length<256).slice(0,10);"
"if(!l.length){$('cmsg').textContent='Nothing found, enter the stream below';return}"
"l.forEach(x=>{const b=document.createElement('button'),n=x.name.replace(/[|;\\s]+/g,' ').trim().slice(0,30);b.className='st res';"
"b.innerHTML='<b></b><small></small>';b.firstChild.textContent=n;"
"b.lastChild.textContent=[x.countrycode,x.codec,x.bitrate?x.bitrate+' kbps':''].filter(Boolean).join(' · ');"
"b.onclick=()=>{$('cname').value=n;$('curl').value=x.url_resolved||x.url;o.innerHTML='';"
"fetch('https://'+r.h+'.api.radio-browser.info/json/url/'+x.stationuuid).catch(()=>{});custom($('curl').value)};o.appendChild(b)})}"
"$('qb').onclick=search;$('q').onkeydown=e=>{if(e.key==='Enter')search()};"
"async function poll(){try{const r=await fetch('/api/status');if(r.ok)show(await r.json())}catch(e){}}"
"$('play').onclick=()=>cmd(S&&['playing','tuning','retrying'].includes(S.state)?'stop':'play');"
"const vol=$('vol');vol.oninput=()=>{drag=true;$('vv').textContent=vol.value;clearTimeout(t);t=setTimeout(()=>cmd('volume',vol.value),150)};"
"vol.onchange=()=>{clearTimeout(t);cmd('volume',vol.value).then(()=>drag=false)};"
"poll();setInterval(poll,2000);"
"</script></body></html>";

static const char settings_page[] =
"<!DOCTYPE html><html lang=\"en\"><head><meta charset=\"utf-8\">"
"<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
"<title>Radio settings</title><style>"
":root{--bg:#f4f1ea;--fg:#2b2622;--card:#fffdf8;--accent:#b5562c;--muted:#8a8178;--line:#e2dccf}"
"@media(prefers-color-scheme:dark){:root{--bg:#1c1a18;--fg:#eee7dc;--card:#26231f;--accent:#e07b4a;--muted:#9c9287;--line:#3a352f}}"
"*{box-sizing:border-box}body{margin:0;font-family:system-ui,-apple-system,Segoe UI,Roboto,sans-serif;background:var(--bg);color:var(--fg);"
"display:flex;justify-content:center;padding:24px 16px}a{color:var(--muted)}"
"main{width:100%;max-width:420px}h1{font-size:1.1rem;font-weight:600;letter-spacing:.08em;text-transform:uppercase;color:var(--muted);margin:0 0 16px}"
".card{background:var(--card);border:1px solid var(--line);border-radius:16px;padding:20px;margin-bottom:16px}"
".lbl{display:block;color:var(--muted);font-size:.9rem;margin-bottom:8px}.hint{color:var(--muted);font-size:.85rem;margin:0 0 12px}"
"#clock{font-size:1.3rem;font-weight:600}"
".rule{border:1px solid var(--line);border-radius:12px;padding:12px;margin-bottom:10px}"
".days{display:flex;gap:4px;margin-bottom:10px}.day{flex:1;padding:8px 0;border:1px solid var(--line);border-radius:8px;background:transparent;color:var(--fg);font-weight:600}"
".day.on{background:var(--accent);border-color:var(--accent);color:#fff}"
".r2{display:flex;gap:8px;margin-bottom:8px}.r2 label{flex:1;font-size:.8rem;color:var(--muted)}"
"input,select{width:100%;padding:8px;font-size:1rem;border:1px solid var(--line);border-radius:8px;background:transparent;color:var(--fg)}"
"select{flex:1}.del,#add{padding:8px 12px;border:1px solid var(--line);border-radius:8px;background:transparent;color:var(--fg)}"
".chk{display:flex;gap:10px;align-items:center}.chk input{width:auto}details{margin-top:14px;color:var(--muted);font-size:.9rem}"
"#save{width:100%;padding:14px;font-size:1.05rem;font-weight:600;border:0;border-radius:12px;background:var(--accent);color:#fff}"
"#msg{text-align:center;color:var(--muted);margin-top:10px;min-height:1.2em}"
"</style></head><body><main><h1>Settings</h1><p><a href=\"/\">&larr; Radio</a></p>"
"<div class=\"card\"><span class=\"lbl\">Device time</span><div id=\"clock\">&nbsp;</div></div>"
"<div class=\"card\"><span class=\"lbl\">Schedule</span>"
"<p class=\"hint\">Starts the radio on the chosen days. Leave Stop empty to keep playing. "
"A running Spotify or Bluetooth stream is never interrupted.</p>"
"<div id=\"rules\"></div><p id=\"none\" class=\"hint\">No schedule.</p><button id=\"add\">+ Add</button></div>"
"<div class=\"card\"><label class=\"chk\"><input type=\"checkbox\" id=\"rb\">Restart at 04:00 when nothing is playing</label>"
"<details><summary>Advanced</summary><label class=\"lbl\" style=\"margin-top:10px\">Time zone (POSIX)"
"<input id=\"tz\" placeholder=\"CET-1CEST,M3.5.0,M10.5.0/3\"></label></details></div>"
"<button id=\"save\">Save</button><div id=\"msg\"></div></main><script>"
"const $=id=>document.getElementById(id),D=['M','T','W','T','F','S','S'];let ST=[];"
"function upd(){const n=$('rules').children.length;$('add').disabled=n>=8;$('none').style.display=n?'none':'';$('msg').textContent=''}"
"function row(r){r=r||{days:'1111100',start:'07:00',stop:'',station:-1};const d=document.createElement('div');d.className='rule';"
"let h='<div class=\"days\">';for(let i=0;i<7;i++)h+='<button type=\"button\" class=\"day'+(r.days[i]=='1'?' on':'')+'\">'+D[i]+'</button>';"
"h+='</div><div class=\"r2\"><label>Start<input type=\"time\" class=\"st\"></label><label>Stop<input type=\"time\" class=\"sp\"></label></div>'"
"+'<div class=\"r2\"><select class=\"sta\"></select><button type=\"button\" class=\"del\">Remove</button></div>';"
"d.innerHTML=h;d.querySelector('.st').value=r.start;d.querySelector('.sp').value=r.stop;"
"const s=d.querySelector('.sta');s.add(new Option('Last played station',-1));ST.forEach((n,i)=>s.add(new Option(n,i)));s.value=r.station;"
"d.querySelectorAll('.day').forEach(b=>b.onclick=()=>b.classList.toggle('on'));"
"d.querySelector('.del').onclick=()=>{d.remove();upd()};$('rules').appendChild(d);upd()}"
"function clock(s){$('clock').textContent=s.synced?s.time:'Not synchronised yet (needs internet)'}"
"async function load(){const s=await(await fetch('/api/settings')).json();ST=s.stations;clock(s);"
"$('tz').value=s.tz;$('rb').checked=s.reboot;$('rules').innerHTML='';s.schedule.forEach(row);upd()}"
"$('add').onclick=()=>row();"
"$('save').onclick=async()=>{const p=[];let bad=false;"
"[...$('rules').children].forEach(d=>{const days=[...d.querySelectorAll('.day')].map(b=>b.classList.contains('on')?'1':'0').join('');"
"const st=d.querySelector('.st').value,sp=d.querySelector('.sp').value;if(days=='0000000'||!st){bad=true;return}"
"p.push(days+','+st+','+sp+','+d.querySelector('.sta').value)});"
"if(bad){$('msg').textContent='Each rule needs a start time and at least one day';return}"
"const b='schedule='+encodeURIComponent(p.join(';'))+'&reboot='+($('rb').checked?1:0)+'&tz='+encodeURIComponent($('tz').value.trim());"
"try{const r=await fetch('/api/settings',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:b});"
"$('msg').textContent=r.ok?'Saved':await r.text();if(r.ok)load()}catch(e){$('msg').textContent='Radio not reachable'}};"
"load();setInterval(async()=>{try{clock(await(await fetch('/api/settings')).json())}catch(e){}},30000);"
"</script></body></html>";

static esp_err_t send_status(httpd_req_t *req) {
	char buf[1024];
	radio_status_json(buf, sizeof(buf));
	httpd_resp_set_type(req, "application/json");
	httpd_resp_set_hdr(req, "Cache-Control", "no-store");
	return httpd_resp_send(req, buf, strlen(buf));
}

/* local IPv4 address of this connection (the server socket is IPv6 with IPv4-mapped addresses) */
static uint32_t local_ip(httpd_req_t *req) {
	struct sockaddr_storage a;
	socklen_t l = sizeof(a);
	if (getsockname(httpd_req_to_sockfd(req), (struct sockaddr *)&a, &l)) return 0;
	if (a.ss_family == AF_INET) return ((struct sockaddr_in *)&a)->sin_addr.s_addr;
#if LWIP_IPV6
	if (a.ss_family == AF_INET6) return ((struct sockaddr_in6 *)&a)->sin6_addr.un.u32_addr[3];
#endif
	return 0;
}

static esp_err_t redirect_to_setup(httpd_req_t *req) {
	struct in_addr ip = { .s_addr = local_ip(req) };
	char url[48];
	if (radio_setup_port == 80) snprintf(url, sizeof(url), "http://%s/", inet_ntoa(ip));
	else snprintf(url, sizeof(url), "http://%s:%d/", inet_ntoa(ip), radio_setup_port);
	httpd_resp_set_status(req, "302 Found");
	httpd_resp_set_hdr(req, "Location", url);
	httpd_resp_set_type(req, "text/html");
	char body[128];
	snprintf(body, sizeof(body), "<a href=\"%s\">Device settings</a>", url);
	return httpd_resp_send(req, body, strlen(body));
}

/* requests on the setup hotspot belong to the captive portal of the setup UI */
static bool via_setup_hotspot(httpd_req_t *req) {
	return ap_ip && radio_setup_port != radio_port && local_ip(req) == ap_ip;
}

static esp_err_t not_found(httpd_req_t *req, httpd_err_code_t err) {
	if (radio_setup_port != radio_port) return redirect_to_setup(req);
	httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
	return ESP_OK;
}

static esp_err_t root_get(httpd_req_t *req) {
	if (via_setup_hotspot(req)) return redirect_to_setup(req);
	httpd_resp_set_type(req, "text/html");
	httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
	return httpd_resp_send(req, page, sizeof(page) - 1);
}

static esp_err_t status_get(httpd_req_t *req) {
	return send_status(req);
}

static esp_err_t cmd_post(httpd_req_t *req) {
	char query[96] = "", action[16] = "", value[12] = "";
	httpd_req_get_url_query_str(req, query, sizeof(query));
	httpd_query_key_value(query, "action", action, sizeof(action));
	httpd_query_key_value(query, "value", value, sizeof(value));
	int v = atoi(value);

	bool ok = true;
	if      (!strcmp(action, "play"))    radio_cmd(RADIO_CMD_PLAY, 0);
	else if (!strcmp(action, "stop"))    radio_cmd(RADIO_CMD_STOP, 0);
	else if (!strcmp(action, "toggle"))  radio_cmd(RADIO_CMD_TOGGLE, 0);
	else if (!strcmp(action, "next"))    radio_cmd(RADIO_CMD_NEXT, 0);
	else if (!strcmp(action, "prev"))    radio_cmd(RADIO_CMD_PREV, 0);
	else if (!strcmp(action, "station")) radio_cmd(RADIO_CMD_STATION, v);
	else if (!strcmp(action, "volume"))  radio_cmd(RADIO_CMD_VOLUME, v < 0 ? 0 : v > 100 ? 100 : v);
	else ok = false;

	if (!ok) {
		httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "unknown action");
		return ESP_OK;
	}
	/* give the radio task a moment so the returned status reflects the command */
	vTaskDelay(pdMS_TO_TICKS(150));
	return send_status(req);
}

static void url_decode(char *s) {
	char *o = s;
	for (; *s; s++) {
		if (*s == '+') *o++ = ' ';
		else if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
			char h[3] = { s[1], s[2], 0 };
			*o++ = (char)strtol(h, NULL, 16);
			s += 2;
		} else *o++ = *s;
	}
	*o = '\0';
}

static esp_err_t custom_post(httpd_req_t *req) {
	char body[512], name[32] = "", url[256] = "";
	int len = req->content_len < sizeof(body) - 1 ? req->content_len : sizeof(body) - 1;
	int got = 0;
	while (got < len) {
		int n = httpd_req_recv(req, body + got, len - got);
		if (n <= 0) break;
		got += n;
	}
	body[got] = '\0';

	/* values are percent-encoded; decode after extracting */
	httpd_query_key_value(body, "name", name, sizeof(name));
	httpd_query_key_value(body, "url", url, sizeof(url));
	url_decode(name);
	url_decode(url);
	for (char *p = name; *p; p++) if (*p == '|' || *p == ';') *p = ' ';

	if (!radio_set_custom(name, url)) {
		httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid URL (must start with http://, max 255 characters)");
		return ESP_OK;
	}
	vTaskDelay(pdMS_TO_TICKS(200));
	return send_status(req);
}

static esp_err_t send_settings(httpd_req_t *req) {
	char buf[1280];
	radio_settings_json(buf, sizeof(buf));
	httpd_resp_set_type(req, "application/json");
	httpd_resp_set_hdr(req, "Cache-Control", "no-store");
	return httpd_resp_send(req, buf, strlen(buf));
}

static esp_err_t settings_page_get(httpd_req_t *req) {
	if (via_setup_hotspot(req)) return redirect_to_setup(req);
	httpd_resp_set_type(req, "text/html");
	httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
	return httpd_resp_send(req, settings_page, sizeof(settings_page) - 1);
}

static esp_err_t settings_get(httpd_req_t *req) {
	return send_settings(req);
}

static esp_err_t settings_post(httpd_req_t *req) {
	char body[1024], sched[640] = "", tz[200] = "", reboot[4] = "1";
	int len = req->content_len < sizeof(body) - 1 ? req->content_len : sizeof(body) - 1;
	int got = 0;
	while (got < len) {
		int n = httpd_req_recv(req, body + got, len - got);
		if (n <= 0) break;
		got += n;
	}
	body[got] = '\0';

	httpd_query_key_value(body, "schedule", sched, sizeof(sched));
	httpd_query_key_value(body, "tz", tz, sizeof(tz));
	httpd_query_key_value(body, "reboot", reboot, sizeof(reboot));
	url_decode(sched);
	url_decode(tz);

	if (!radio_settings_set(sched, reboot[0] == '1', tz)) {
		httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid schedule or time zone");
		return ESP_OK;
	}
	vTaskDelay(pdMS_TO_TICKS(200));
	return send_settings(req);
}

void radio_web_start(int port) {
	if (server) return;

	radio_port = port;
	char *p = config_alloc_get(NVS_TYPE_STR, "http_port");
	if (p) {
		int v = atoi(p);
		if (v > 0 && v < 65536) radio_setup_port = v;
		free(p);
	}
	p = config_alloc_get(NVS_TYPE_STR, "ap_ip_address");
	ap_ip = inet_addr(p && *p ? p : "192.168.4.1");
	free(p);
	if (ap_ip == IPADDR_NONE) ap_ip = 0;

	if (port == radio_setup_port) {
		ESP_LOGE(TAG, "radio page and setup UI both on port %d - set NVS http_port or radio_http_port", port);
		return;
	}

	httpd_config_t config = HTTPD_DEFAULT_CONFIG();
	config.server_port = port;
	config.ctrl_port = 32769;          /* the main web UI uses the default 32768 */
	config.max_open_sockets = 2;
	config.max_uri_handlers = 8;
	config.lru_purge_enable = true;
	config.backlog_conn = 2;
	config.stack_size = 6 * 1024;

	if (httpd_start(&server, &config) != ESP_OK) {
		ESP_LOGE(TAG, "cannot start web page on port %d", port);
		server = NULL;
		return;
	}

	const httpd_uri_t uris[] = {
		{ .uri = "/",           .method = HTTP_GET,  .handler = root_get },
		{ .uri = "/api/status", .method = HTTP_GET,  .handler = status_get },
		{ .uri = "/api/cmd",    .method = HTTP_POST, .handler = cmd_post },
		{ .uri = "/api/custom", .method = HTTP_POST, .handler = custom_post },
		{ .uri = "/settings",     .method = HTTP_GET,  .handler = settings_page_get },
		{ .uri = "/api/settings", .method = HTTP_GET,  .handler = settings_get },
		{ .uri = "/api/settings", .method = HTTP_POST, .handler = settings_post },
	};
	for (int i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) httpd_register_uri_handler(server, &uris[i]);
	httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, not_found);

	ESP_LOGI(TAG, "radio control page on port %d, setup UI on port %d", port, radio_setup_port);

	identity_init();
	const esp_timer_create_args_t targs = { .callback = mdns_announce, .name = "radio_mdns" };
	if (esp_timer_create(&targs, &mdns_timer) == ESP_OK) esp_timer_start_once(mdns_timer, 1000 * 1000);
}
