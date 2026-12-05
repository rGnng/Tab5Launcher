#include "../../src/tab5_home.h"

#include "../../src/idf/idf_web_server.h"
#include "../../src/idf/idf_wifi.h"
#include "../../src/idf/launcher_platform.h"
#include "../../src/nvs_helpers.h"
#include "../../src/sd_functions.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <globals.h>
#include <vector>

namespace {
constexpr char kNetNs[] = "tab5ui";
constexpr char kWifiSsidKey[] = "wifi_ssid";
constexpr char kWifiPwdKey[] = "wifi_pwd";
constexpr char kWifiFilePath[] = "/wifi.txt";

SemaphoreHandle_t sdMutex = nullptr;
SemaphoreHandle_t stateMutex = nullptr;
httpd_handle_t httpServer = nullptr;

std::atomic<bool> netStarted{false};
std::atomic<bool> wifiConnected{false};
std::atomic<bool> credsChanged{false};

String currentIp;
String currentStatus = "WiFi...";

void ensureMutexes() {
    if (!sdMutex) sdMutex = xSemaphoreCreateRecursiveMutex();
    if (!stateMutex) stateMutex = xSemaphoreCreateMutex();
}

void setNetState(bool connected, const String &ip, const String &status) {
    ensureMutexes();
    wifiConnected.store(connected);
    if (stateMutex && xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
        currentIp = ip;
        currentStatus = status;
        xSemaphoreGive(stateMutex);
    }
}

String urlDecode(const String &src) {
    String out;
    out.reserve(src.length());
    for (size_t i = 0; i < src.length(); ++i) {
        if (src[i] == '%' && i + 2 < src.length()) {
            char hex[3] = {src[i + 1], src[i + 2], '\0'};
            char *end = nullptr;
            unsigned long val = strtoul(hex, &end, 16);
            if (end == hex + 2) {
                out += static_cast<char>(val);
                i += 2;
                continue;
            }
        } else if (src[i] == '+') {
            out += ' ';
            continue;
        }
        out += src[i];
    }
    return out;
}

String jsonEscape(const String &s) {
    String out;
    out.reserve(s.length() + 4);
    for (size_t i = 0; i < s.length(); ++i) {
        const char c = s[i];
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (static_cast<unsigned char>(c) >= 0x20) {
            out += c;
        }
    }
    return out;
}

bool parseWifiTxt(const String &content, String &ssidOut, String &pwdOut) {
    std::vector<String> lines;
    int start = 0;
    const int len = content.length();
    while (start <= len) {
        int nl = content.indexOf('\n', start);
        if (nl < 0) nl = len;
        String line = content.substring(start, nl);
        line.replace("\r", "");
        line.trim();
        if (!line.isEmpty() && !line.startsWith("#")) lines.push_back(line);
        start = nl + 1;
    }
    if (lines.empty()) return false;

    bool foundKv = false;
    String kvSsid, kvPwd;
    for (const String &line : lines) {
        const int eq = line.indexOf('=');
        if (eq <= 0) continue;
        String key = line.substring(0, eq);
        String val = line.substring(eq + 1);
        key.trim();
        val.trim();
        if (val.length() >= 2 && val.startsWith("\"") && val.endsWith("\"")) {
            val = val.substring(1, val.length() - 1);
        }
        if (key.equalsIgnoreCase("ssid")) {
            kvSsid = val;
            foundKv = true;
        } else if (
            key.equalsIgnoreCase("password") || key.equalsIgnoreCase("pwd") || key.equalsIgnoreCase("pass") ||
            key.equalsIgnoreCase("psk")
        ) {
            kvPwd = val;
            foundKv = true;
        }
    }
    if (foundKv) {
        if (kvSsid.isEmpty()) return false;
        ssidOut = kvSsid;
        pwdOut = kvPwd;
        return true;
    }

    ssidOut = lines[0];
    pwdOut = lines.size() > 1 ? lines[1] : "";
    return !ssidOut.isEmpty();
}

String extractQueryParam(httpd_req_t *req, const char *key) {
    const size_t qlen = httpd_req_get_url_query_len(req);
    if (qlen == 0 || qlen > 512) return "";
    String query;
    query.reserve(qlen + 1);
    std::vector<char> buf(qlen + 1, 0);
    if (httpd_req_get_url_query_str(req, buf.data(), buf.size()) != ESP_OK) return "";
    std::vector<char> val(256, 0);
    if (httpd_query_key_value(buf.data(), key, val.data(), val.size()) != ESP_OK) return "";
    return urlDecode(String(val.data()));
}

String extractFileNameFromUri(httpd_req_t *req, const char *prefix) {
    String uri(req->uri);
    const int q = uri.indexOf('?');
    if (q >= 0) uri = uri.substring(0, q);
    const size_t plen = strlen(prefix);
    if (!uri.startsWith(prefix)) return "";
    return urlDecode(uri.substring(plen));
}

esp_err_t sendJson(httpd_req_t *req, const char *status, const String &body) {
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, body.c_str(), body.length());
}

const char kIndexHtml[] = R"HTML(<!doctype html>
<html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Tab5Launcher /tab5app</title>
<style>
body{font-family:system-ui,sans-serif;background:#111;color:#eee;max-width:760px;margin:20px auto;padding:0 16px}
h1{font-size:20px;margin:0 0 12px}
.bar{display:flex;gap:8px;align-items:center;margin:12px 0;flex-wrap:wrap}
button,input[type=file]{background:#222;color:#eee;border:1px solid #444;padding:8px 12px;border-radius:4px;cursor:pointer}
button:hover{background:#333}
table{width:100%;border-collapse:collapse;margin-top:12px}
th,td{text-align:left;padding:8px;border-bottom:1px solid #2a2a2a}
td.sz{text-align:right;font-variant-numeric:tabular-nums;color:#aaa}
td.act{text-align:right;white-space:nowrap}
a{color:#8cf;text-decoration:none;margin-right:10px}
#msg{color:#9d9;min-height:20px;font-size:14px}
</style></head><body>
<h1>Tab5Launcher &mdash; /tab5app</h1>
<div class="bar">
<input id="f" type="file" multiple>
<button onclick="up()">Upload</button>
<button onclick="load()">Refresh</button>
</div>
<div id="msg"></div>
<table><thead><tr><th>File</th><th style="text-align:right">Size</th><th style="text-align:right">Actions</th></tr></thead>
<tbody id="tb"></tbody></table>
<script>
const $=id=>document.getElementById(id);
function fmt(b){return b>=1048576?(b/1048576).toFixed(2)+' MiB':b>=1024?(b/1024).toFixed(1)+' KiB':b+' B';}
async function load(){
  const r=await fetch('/api/files'); const a=await r.json();
  const tb=$('tb'); tb.innerHTML='';
  if(!a.length){tb.innerHTML='<tr><td colspan="3" style="color:#888">No files in /tab5app</td></tr>';return;}
  for(const x of a){
    const enc=encodeURIComponent(x.name);
    const tr=document.createElement('tr');
    tr.innerHTML=`<td>${x.name.replace(/</g,'&lt;')}</td><td class="sz">${fmt(x.size)}</td>`+
      `<td class="act"><a href="/files/${enc}">Download</a><button onclick="del('${enc}')">Delete</button></td>`;
    tb.appendChild(tr);
  }
}
async function up(){
  const files=$('f').files; if(!files.length) return;
  for(const file of files){
    $('msg').textContent='Uploading '+file.name+'...';
    const r=await fetch('/files/'+encodeURIComponent(file.name),{method:'PUT',body:file});
    const j=await r.json();
    $('msg').textContent=j.ok?('Uploaded '+j.name+' ('+fmt(j.size)+')'):('Error: '+(j.error||r.status));
  }
  $('f').value=''; load();
}
async function del(enc){
  const r=await fetch('/files/'+enc,{method:'DELETE'});
  const j=await r.json();
  $('msg').textContent=j.ok?('Deleted '+j.name):('Error: '+(j.error||r.status));
  load();
}
load();
</script></body></html>)HTML";

esp_err_t handleIndex(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, kIndexHtml, strlen(kIndexHtml));
}

esp_err_t handleStatus(httpd_req_t *req) {
    String body = "{\"ip\":\"" + jsonEscape(tab5NetIp()) + "\",\"sd\":" + (sdcardMounted ? "true" : "false") +
                  ",\"countdown\":" + (tab5HomeCountdownActive() ? "true" : "false") + ",\"default_app\":\"" +
                  jsonEscape(tab5HomeDefaultApp()) + "\",\"app_dir\":\"/tab5app\"}";
    return sendJson(req, "200 OK", body);
}

esp_err_t handlePause(httpd_req_t *req) {
    tab5HomePauseBoot();
    return sendJson(req, "200 OK", "{\"ok\":true,\"countdown\":false}");
}

esp_err_t handleListFiles(httpd_req_t *req) {
    if (!sdcardMounted) return sendJson(req, "503 Service Unavailable", "{\"error\":\"sd_not_mounted\"}");

    struct Entry {
        String name;
        size_t size;
    };
    std::vector<Entry> list;
    tab5SdLock();
    if (tab5EnsureAppDir()) {
        File dir = SDM.open(tab5AppDir);
        if (dir && dir.isDirectory()) {
            File f = dir.openNextFile();
            while (f) {
                if (!f.isDirectory()) {
                    String name = String(f.name());
                    const int slash = name.lastIndexOf('/');
                    if (slash >= 0) name = name.substring(slash + 1);
                    if (!name.isEmpty() && !name.startsWith(".")) {
                        list.push_back({name, static_cast<size_t>(f.size())});
                    }
                }
                f.close();
                f = dir.openNextFile();
            }
            dir.close();
        }
    }
    tab5SdUnlock();

    std::sort(list.begin(), list.end(), [](const Entry &a, const Entry &b) {
        return a.name.compareTo(b.name) < 0;
    });

    String out = "[";
    for (size_t i = 0; i < list.size(); ++i) {
        if (i) out += ",";
        out += "{\"name\":\"" + jsonEscape(list[i].name) + "\",\"size\":" + String(list[i].size) + "}";
    }
    out += "]";
    return sendJson(req, "200 OK", out);
}

esp_err_t handleDownload(httpd_req_t *req) {
    String name = extractFileNameFromUri(req, "/files/");
    if (name.isEmpty()) name = extractQueryParam(req, "name");
    if (!tab5ValidAppFilename(name)) return sendJson(req, "400 Bad Request", "{\"error\":\"invalid_name\"}");
    if (!sdcardMounted) return sendJson(req, "503 Service Unavailable", "{\"error\":\"sd_not_mounted\"}");

    const String path = String(tab5AppDir) + "/" + name;
    tab5SdLock();
    File f = SDM.open(path, FILE_READ);
    if (!f || f.isDirectory()) {
        if (f) f.close();
        tab5SdUnlock();
        return sendJson(req, "404 Not Found", "{\"error\":\"not_found\"}");
    }

    httpd_resp_set_type(req, "application/octet-stream");
    String disp = "attachment; filename=\"" + name + "\"";
    httpd_resp_set_hdr(req, "Content-Disposition", disp.c_str());

    static uint8_t buf[4096];
    esp_err_t res = ESP_OK;
    while (true) {
        const size_t n = f.read(buf, sizeof(buf));
        if (n == 0) break;
        res = httpd_resp_send_chunk(req, reinterpret_cast<const char *>(buf), n);
        if (res != ESP_OK) break;
    }
    f.close();
    tab5SdUnlock();

    if (res == ESP_OK) res = httpd_resp_send_chunk(req, nullptr, 0);
    return res;
}

esp_err_t handleUpload(httpd_req_t *req) {
    tab5HomePauseBoot();
    String name = extractFileNameFromUri(req, "/files/");
    if (name.isEmpty()) name = extractQueryParam(req, "name");
    if (!tab5ValidAppFilename(name)) return sendJson(req, "400 Bad Request", "{\"error\":\"invalid_name\"}");
    if (!sdcardMounted) return sendJson(req, "503 Service Unavailable", "{\"error\":\"sd_not_mounted\"}");

    const String path = String(tab5AppDir) + "/" + name;
    tab5SdLock();
    if (!tab5EnsureAppDir()) {
        tab5SdUnlock();
        return sendJson(req, "500 Internal Server Error", "{\"error\":\"mkdir_failed\"}");
    }
    File f = SDM.open(path, FILE_WRITE);
    if (!f) {
        tab5SdUnlock();
        return sendJson(req, "500 Internal Server Error", "{\"error\":\"open_failed\"}");
    }

    static uint8_t buf[4096];
    size_t remaining = req->content_len;
    size_t total = 0;
    bool ok = true;
    while (remaining > 0) {
        const size_t toRead = std::min(sizeof(buf), remaining);
        const int got = httpd_req_recv(req, reinterpret_cast<char *>(buf), toRead);
        if (got == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (got <= 0) {
            ok = false;
            break;
        }
        if (f.write(buf, static_cast<size_t>(got)) != static_cast<size_t>(got)) {
            ok = false;
            break;
        }
        remaining -= static_cast<size_t>(got);
        total += static_cast<size_t>(got);
    }
    f.flush();
    f.close();
    if (!ok) SDM.remove(path);
    tab5SdUnlock();

    if (!ok) return sendJson(req, "500 Internal Server Error", "{\"error\":\"write_failed\"}");
    return sendJson(
        req, "200 OK", "{\"ok\":true,\"name\":\"" + jsonEscape(name) + "\",\"size\":" + String(total) + "}"
    );
}

esp_err_t handleDelete(httpd_req_t *req) {
    String name = extractFileNameFromUri(req, "/files/");
    if (name.isEmpty()) name = extractQueryParam(req, "name");
    if (!tab5ValidAppFilename(name)) return sendJson(req, "400 Bad Request", "{\"error\":\"invalid_name\"}");
    if (!sdcardMounted) return sendJson(req, "503 Service Unavailable", "{\"error\":\"sd_not_mounted\"}");

    const String path = String(tab5AppDir) + "/" + name;
    tab5SdLock();
    const bool exists = SDM.exists(path);
    const bool removed = exists && SDM.remove(path);
    tab5SdUnlock();

    if (!exists) return sendJson(req, "404 Not Found", "{\"error\":\"not_found\"}");
    if (!removed) return sendJson(req, "500 Internal Server Error", "{\"error\":\"delete_failed\"}");
    return sendJson(req, "200 OK", "{\"ok\":true,\"name\":\"" + jsonEscape(name) + "\"}");
}

esp_err_t handleInstall(httpd_req_t *req) {
    String name = extractQueryParam(req, "name");
    if (!tab5ValidAppFilename(name)) return sendJson(req, "400 Bad Request", "{\"error\":\"invalid_name\"}");
    if (!sdcardMounted) return sendJson(req, "503 Service Unavailable", "{\"error\":\"sd_not_mounted\"}");

    const String path = String(tab5AppDir) + "/" + name;
    tab5SdLock();
    const bool exists = SDM.exists(path);
    tab5SdUnlock();
    if (!exists) return sendJson(req, "404 Not Found", "{\"error\":\"not_found\"}");

    if (!tab5HomeRequestInstall(name)) {
        return sendJson(req, "500 Internal Server Error", "{\"error\":\"install_request_failed\"}");
    }
    return sendJson(req, "200 OK", "{\"ok\":true,\"installing\":\"" + jsonEscape(path) + "\"}");
}

void startHttpServer() {
    if (httpServer) return;
    httpServer = launcherWebServerStart(80);
    if (!httpServer) {
        launcherConsolePrintln("Tab5Launcher HTTP :80 failed to start");
        return;
    }

    static const httpd_uri_t routes[] = {
        {"/",          HTTP_GET,    handleIndex,     nullptr},
        {"/status",    HTTP_GET,    handleStatus,    nullptr},
        {"/pause",     HTTP_POST,   handlePause,     nullptr},
        {"/api/files", HTTP_GET,    handleListFiles, nullptr},
        {"/files/*",   HTTP_GET,    handleDownload,  nullptr},
        {"/files/*",   HTTP_PUT,    handleUpload,    nullptr},
        {"/files/*",   HTTP_DELETE, handleDelete,    nullptr},
        {"/download",  HTTP_GET,    handleDownload,  nullptr},
        {"/upload",    HTTP_POST,   handleUpload,    nullptr},
        {"/delete",    HTTP_POST,   handleDelete,    nullptr},
        {"/install",   HTTP_POST,   handleInstall,   nullptr},
    };
    for (const auto &r : routes) httpd_register_uri_handler(httpServer, &r);
    launcherConsolePrintf("Tab5Launcher HTTP :80 ready: http://%s/\n", tab5NetIp().c_str());
}

void netTask(void *) {
    tab5NetSyncWifiFromSd();

    while (true) {
        const String targetSsid = lnvs::getString(kNetNs, kWifiSsidKey, 64);
        const String targetPwd = lnvs::getString(kNetNs, kWifiPwdKey, 64);

        if (targetSsid.isEmpty()) {
            setNetState(false, "", "No WiFi");
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }

        if (!hostedWifiAvailable) {
            setNetState(false, "", "WiFi N/A");
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }

        const bool forceReconnect = credsChanged.exchange(false);
        if (launcherWifiIsConnected() && !forceReconnect) {
            const std::string ip = launcherWifiLocalIp();
            const String ipStr = ip.empty() ? String("Connected") : String(ip.c_str());
            if (!wifiConnected.load() || tab5NetIp() != ipStr) {
                setNetState(true, ipStr, ipStr);
                startHttpServer();
            }
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }

        setNetState(false, "", "WiFi...");
        launcherConsolePrintf("Tab5Launcher connecting WiFi: %s\n", targetSsid.c_str());

        bool ok = false;
        for (int attempt = 0; attempt < 24; ++attempt) {
            if (credsChanged.load()) break;
            const LauncherWifiConnectState st =
                launcherWifiConnectStatus(targetSsid.c_str(), targetPwd.c_str(), 500);
            if (st == LauncherWifiConnectState::Connected) {
                ok = true;
                break;
            }
            if (st == LauncherWifiConnectState::WrongPassword || st == LauncherWifiConnectState::Failed) {
                break;
            }
        }

        if (ok) {
            const std::string ip = launcherWifiLocalIp();
            const String ipStr = ip.empty() ? String("Connected") : String(ip.c_str());
            setNetState(true, ipStr, ipStr);
            launcherConsolePrintf("Tab5Launcher WiFi connected: %s\n", ipStr.c_str());
            startHttpServer();
        } else {
            setNetState(false, "", "WiFi err");
            vTaskDelay(pdMS_TO_TICKS(5000));
        }
    }
}
} // namespace

void tab5SdLock() {
    ensureMutexes();
    if (sdMutex) xSemaphoreTakeRecursive(sdMutex, portMAX_DELAY);
}

void tab5SdUnlock() {
    if (sdMutex) xSemaphoreGiveRecursive(sdMutex);
}

bool tab5ValidAppFilename(const String &name) {
    if (name.isEmpty() || name.length() > 120) return false;
    if (name == "." || name == "..") return false;
    if (name.indexOf('/') >= 0 || name.indexOf('\\') >= 0 || name.indexOf("..") >= 0) return false;
    return true;
}

bool tab5EnsureAppDir() {
    if (!sdcardMounted) return false;
    if (SDM.exists(tab5AppDir)) {
        File d = SDM.open(tab5AppDir);
        const bool isDir = d && d.isDirectory();
        if (d) d.close();
        return isDir;
    }
    return SDM.mkdir(tab5AppDir);
}

void tab5NetSyncWifiFromSd() {
    if (!sdcardMounted) return;
    String content;
    tab5SdLock();
    if (SDM.exists(kWifiFilePath)) {
        File f = SDM.open(kWifiFilePath, FILE_READ);
        if (f && !f.isDirectory()) {
            const size_t sz = std::min<size_t>(f.size(), 512);
            std::vector<char> buf(sz + 1, 0);
            const size_t n = f.readBytes(buf.data(), sz);
            buf[n] = '\0';
            content = String(buf.data());
        }
        if (f) f.close();
    }
    tab5SdUnlock();

    if (content.isEmpty()) return;
    String fileSsid, filePwd;
    if (!parseWifiTxt(content, fileSsid, filePwd)) return;

    const String nvsSsid = lnvs::getString(kNetNs, kWifiSsidKey, 64);
    const String nvsPwd = lnvs::getString(kNetNs, kWifiPwdKey, 64);
    if (fileSsid != nvsSsid || filePwd != nvsPwd) {
        lnvs::setString(kNetNs, kWifiSsidKey, fileSsid.c_str());
        lnvs::setString(kNetNs, kWifiPwdKey, filePwd.c_str());
        credsChanged.store(true);
        launcherConsolePrintf("Tab5Launcher WiFi credentials updated in NVS from %s\n", kWifiFilePath);
    }
}

void tab5NetStart() {
    ensureMutexes();
    if (netStarted.exchange(true)) return;
    xTaskCreate(netTask, "Tab5Net", 6144, nullptr, 1, nullptr);
}

bool tab5NetConnected() { return wifiConnected.load(); }

String tab5NetIp() {
    ensureMutexes();
    String out;
    if (stateMutex && xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
        out = currentIp;
        xSemaphoreGive(stateMutex);
    }
    return out;
}

String tab5NetStatusText() {
    ensureMutexes();
    String out;
    if (stateMutex && xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
        out = currentStatus;
        xSemaphoreGive(stateMutex);
    }
    return out;
}
