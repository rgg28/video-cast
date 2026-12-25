#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <commdlg.h>
#include <string>
#include <vector>
#include <thread>
#include <atomic>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <cctype>
#include <cstring>
#include <cstdlib>
#include <limits>

#pragma comment(lib, "Ws2_32.lib")
#pragma comment(lib, "Comdlg32.lib")

#define IDI_APP_ICON 1
#define ID_BTN_VIDEO 101
#define ID_EDIT_VIDEO 102
#define ID_BTN_SUB 103
#define ID_EDIT_SUB 104
#define ID_BTN_SCAN 105
#define ID_LIST_TV 106
#define ID_BTN_PLAY 107
#define ID_BTN_PAUSE 108
#define ID_BTN_STOP 109
#define ID_STATUS 110

struct TvDevice {
    std::wstring friendlyName;
    std::wstring modelName;
    std::string ip;
    int port = 80;
    std::string controlUrl;
};

HWND hEditVideo = nullptr, hEditSub = nullptr, hListTv = nullptr, hStatus = nullptr;
std::vector<TvDevice> g_devices;
std::wstring g_selectedVideo, g_selectedSub;
std::atomic<bool> g_serverRunning{false};
int g_httpPort = 8899;

static std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &out[0], n, nullptr, nullptr);
    out.resize(static_cast<size_t>(n - 1));
    return out;
}

static std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (n <= 1) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &out[0], n);
    out.resize(static_cast<size_t>(n - 1));
    return out;
}

static void SetStatus(const std::wstring& msg) {
    if (hStatus) SetWindowTextW(hStatus, msg.c_str());
}

static std::string XmlEscape(const std::string& value) {
    std::string out;
    for (char c : value) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&apos;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        default: out += c; break;
        }
    }
    return out;
}

static std::string XmlUnescape(const std::string& value) {
    std::string out = value;
    const std::pair<const char*, const char*> entities[] = {
        {"&amp;", "&"}, {"&quot;", "\""}, {"&apos;", "'"}, {"&lt;", "<"}, {"&gt;", ">"}
    };
    for (const auto& e : entities) {
        size_t p = 0;
        while ((p = out.find(e.first, p)) != std::string::npos) {
            out.replace(p, std::strlen(e.first), e.second);
            p += std::strlen(e.second);
        }
    }
    return out;
}

static std::string GetLocalIPForTarget(const std::string& targetIp) {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return "127.0.0.1";
    sockaddr_in dest{};
    dest.sin_family = AF_INET;
    dest.sin_port = htons(80);
    if (inet_pton(AF_INET, targetIp.c_str(), &dest.sin_addr) != 1 ||
        connect(s, reinterpret_cast<sockaddr*>(&dest), sizeof(dest)) == SOCKET_ERROR) {
        closesocket(s);
        return "127.0.0.1";
    }
    sockaddr_in local{};
    int len = sizeof(local);
    std::string result = "127.0.0.1";
    if (getsockname(s, reinterpret_cast<sockaddr*>(&local), &len) == 0) {
        char ip[INET_ADDRSTRLEN]{};
        if (inet_ntop(AF_INET, &local.sin_addr, ip, sizeof(ip))) result = ip;
    }
    closesocket(s);
    return result;
}

static std::string HttpRequest(const std::string& ip, int port, const std::string& method,
    const std::string& path, const std::string& headers, const std::string& body) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return {};
    DWORD timeout = 4000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(port));
    if (inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1 ||
        connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        closesocket(s);
        return {};
    }

    std::ostringstream req;
    req << method << " " << path << " HTTP/1.1\r\n"
        << "Host: " << ip << ":" << port << "\r\n"
        << "Connection: close\r\n" << headers;
    if (!body.empty()) req << "Content-Length: " << body.size() << "\r\n";
    req << "\r\n" << body;
    const std::string raw = req.str();

    size_t sent = 0;
    while (sent < raw.size()) {
        int n = send(s, raw.data() + sent, static_cast<int>(raw.size() - sent), 0);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }

    std::string response;
    char buf[4096];
    int n = 0;
    while ((n = recv(s, buf, sizeof(buf), 0)) > 0) response.append(buf, n);
    closesocket(s);
    return response;
}

static std::string ExtractTag(const std::string& xml, const std::string& tag) {
    const std::string open = "<" + tag + ">";
    const std::string close = "</" + tag + ">";
    size_t a = xml.find(open);
    if (a == std::string::npos) return {};
    a += open.size();
    size_t b = xml.find(close, a);
    if (b == std::string::npos) return {};
    return XmlUnescape(xml.substr(a, b - a));
}

static bool ParseHttpUrl(const std::string& url, std::string& ip, int& port, std::string& path) {
    if (url.compare(0, 7, "http://") != 0) return false;
    std::string rest = url.substr(7);
    size_t slash = rest.find('/');
    std::string hostPort = slash == std::string::npos ? rest : rest.substr(0, slash);
    path = slash == std::string::npos ? "/" : rest.substr(slash);
    size_t colon = hostPort.rfind(':');
    ip = colon == std::string::npos ? hostPort : hostPort.substr(0, colon);
    port = 80;
    if (colon != std::string::npos) {
        try { port = std::stoi(hostPort.substr(colon + 1)); }
        catch (...) { return false; }
    }
    return !ip.empty() && port > 0 && port <= 65535;
}

static bool ParseDeviceDescription(const std::string& locationUrl, TvDevice& outDev) {
    std::string path;
    if (!ParseHttpUrl(locationUrl, outDev.ip, outDev.port, path)) return false;
    std::string resp = HttpRequest(outDev.ip, outDev.port, "GET", path, "", "");
    if (resp.empty()) return false;

    std::string friendly = ExtractTag(resp, "friendlyName");
    std::string model = ExtractTag(resp, "modelName");
    outDev.friendlyName = friendly.empty() ? L"Smart TV DLNA" : Utf8ToWide(friendly);
    outDev.modelName = Utf8ToWide(model);

    size_t avPos = resp.find("AVTransport");
    if (avPos == std::string::npos) return false;
    std::string section = resp.substr(avPos);
    std::string ctrl = ExtractTag(section, "controlURL");
    if (ctrl.empty()) return false;

    if (ctrl.compare(0, 7, "http://") == 0) {
        std::string ctrlPath;
        int ctrlPort = 80;
        std::string ctrlIp;
        if (ParseHttpUrl(ctrl, ctrlIp, ctrlPort, ctrlPath)) {
            outDev.ip = ctrlIp;
            outDev.port = ctrlPort;
            outDev.controlUrl = ctrlPath;
        } else return false;
    } else if (ctrl[0] == '/') {
        outDev.controlUrl = ctrl;
    } else {
        size_t lastSlash = path.find_last_of('/');
        outDev.controlUrl = (lastSlash == std::string::npos ? "/" : path.substr(0, lastSlash + 1)) + ctrl;
    }
    return true;
}

static void ScanTvDevices() {
    SetStatus(L"Buscando dispositivos DLNA en la red local...");
    SendMessageW(hListTv, LB_RESETCONTENT, 0, 0);
    g_devices.clear();

    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
        SetStatus(L"No se pudo crear el socket SSDP.");
        return;
    }
    DWORD timeout = 2500;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    sockaddr_in mcast{};
    mcast.sin_family = AF_INET;
    mcast.sin_port = htons(1900);
    inet_pton(AF_INET, "239.255.255.250", &mcast.sin_addr);

    const char* queries[] = {
        "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\nMX: 2\r\nST: urn:schemas-upnp-org:service:AVTransport:1\r\n\r\n",
        "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\nMX: 2\r\nST: urn:schemas-upnp-org:device:MediaRenderer:1\r\n\r\n"
    };
    for (const char* q : queries)
        sendto(s, q, static_cast<int>(std::strlen(q)), 0, reinterpret_cast<sockaddr*>(&mcast), sizeof(mcast));

    std::vector<std::string> seenLocations, seenDevices;
    char buf[4096];
    sockaddr_in sender{};
    int senderLen = sizeof(sender);
    while (true) {
        int n = recvfrom(s, buf, sizeof(buf) - 1, 0, reinterpret_cast<sockaddr*>(&sender), &senderLen);
        if (n <= 0) break;
        buf[n] = '\0';
        std::string packet(buf), lower(packet);
        std::transform(lower.begin(), lower.end(), lower.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        size_t p = lower.find("location:");
        if (p == std::string::npos) continue;
        size_t start = p + 9;
        while (start < packet.size() && (packet[start] == ' ' || packet[start] == '\t')) ++start;
        size_t end = packet.find("\r\n", start);
        if (end == std::string::npos) end = packet.size();
        std::string location = packet.substr(start, end - start);
        if (std::find(seenLocations.begin(), seenLocations.end(), location) != seenLocations.end()) continue;
        seenLocations.push_back(location);

        TvDevice dev;
        if (!ParseDeviceDescription(location, dev)) continue;
        std::string key = dev.ip + ":" + std::to_string(dev.port) + dev.controlUrl;
        if (std::find(seenDevices.begin(), seenDevices.end(), key) != seenDevices.end()) continue;
        seenDevices.push_back(key);
        g_devices.push_back(dev);

        std::wstring label = dev.friendlyName;
        if (!dev.modelName.empty() && dev.modelName != dev.friendlyName) label += L" [" + dev.modelName + L"]";
        label += L"  -  " + Utf8ToWide(dev.ip);
        SendMessageW(hListTv, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
    }
    closesocket(s);

    if (g_devices.empty())
        SetStatus(L"No se encontraron TVs. Verificá que esté encendida en la misma red.");
    else {
        SendMessageW(hListTv, LB_SETCURSEL, 0, 0);
        SetStatus(L"Seleccioná tu TV y presioná Transmitir.");
    }
}

static bool SendAll(SOCKET s, const char* data, size_t length) {
    size_t done = 0;
    while (done < length) {
        int n = send(s, data + done, static_cast<int>(std::min<size_t>(length - done, INT_MAX)), 0);
        if (n <= 0) return false;
        done += static_cast<size_t>(n);
    }
    return true;
}

static void SendHttpError(SOCKET client, int code, const char* reason) {
    std::ostringstream response;
    response << "HTTP/1.1 " << code << " " << reason
        << "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    std::string s = response.str();
    SendAll(client, s.data(), s.size());
}

static void ServeFileResponse(SOCKET client, const std::wstring& filePath,
    const std::string& contentType, const std::string& extraHeaders,
    const std::string& req, bool isHead) {
    std::ifstream file(filePath.c_str(), std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        SendHttpError(client, 404, "Not Found");
        return;
    }
    const std::streamoff endPos = file.tellg();
    if (endPos < 0) {
        SendHttpError(client, 500, "Internal Server Error");
        return;
    }
    const long long fileSize = static_cast<long long>(endPos);
    if (fileSize == 0) {
        std::ostringstream h;
        h << "HTTP/1.1 200 OK\r\nContent-Type: " << contentType
          << "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        std::string hs = h.str();
        SendAll(client, hs.data(), hs.size());
        return;
    }

    long long startByte = 0, endByte = fileSize - 1;
    bool hasRange = false;
    size_t rangePos = req.find("Range:");
    if (rangePos != std::string::npos) {
        size_t valueStart = req.find("bytes=", rangePos);
        if (valueStart != std::string::npos) {
            valueStart += 6;
            size_t lineEnd = req.find("\r\n", valueStart);
            std::string range = req.substr(valueStart, lineEnd == std::string::npos ? std::string::npos : lineEnd - valueStart);
            size_t dash = range.find('-');
            if (dash != std::string::npos) {
                try {
                    std::string first = range.substr(0, dash);
                    std::string last = range.substr(dash + 1);
                    if (first.empty()) {
                        long long suffix = std::stoll(last);
                        if (suffix > 0) startByte = std::max(0LL, fileSize - suffix);
                    } else {
                        startByte = std::stoll(first);
                        if (!last.empty()) endByte = std::stoll(last);
                    }
                    if (startByte < 0 || startByte >= fileSize || endByte < startByte) {
                        SendHttpError(client, 416, "Range Not Satisfiable");
                        return;
                    }
                    endByte = std::min(endByte, fileSize - 1);
                    hasRange = true;
                } catch (...) {
                    SendHttpError(client, 416, "Range Not Satisfiable");
                    return;
                }
            }
        }
    }

    const long long contentLength = endByte - startByte + 1;
    std::ostringstream hdr;
    hdr << (hasRange ? "HTTP/1.1 206 Partial Content\r\n" : "HTTP/1.1 200 OK\r\n");
    if (hasRange) hdr << "Content-Range: bytes " << startByte << "-" << endByte << "/" << fileSize << "\r\n";
    hdr << "Content-Type: " << contentType << "\r\n"
        << "Accept-Ranges: bytes\r\n"
        << "Content-Length: " << contentLength << "\r\n"
        << extraHeaders << "Connection: close\r\n\r\n";
    std::string header = hdr.str();
    if (!SendAll(client, header.data(), header.size()) || isHead) return;

    file.clear();
    file.seekg(static_cast<std::streamoff>(startByte), std::ios::beg);
    const size_t CHUNK = 256 * 1024;
    std::vector<char> buffer(CHUNK);
    long long remaining = contentLength;
    while (remaining > 0 && g_serverRunning) {
        size_t toRead = static_cast<size_t>(std::min<long long>(static_cast<long long>(CHUNK), remaining));
        file.read(buffer.data(), static_cast<std::streamsize>(toRead));
        std::streamsize got = file.gcount();
        if (got <= 0) break;
        if (!SendAll(client, buffer.data(), static_cast<size_t>(got))) break;
        remaining -= got;
    }
}

static void HandleHttpClient(SOCKET client) {
    int flag = 1;
    setsockopt(client, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&flag), sizeof(flag));
    char reqBuf[8192];
    int n = recv(client, reqBuf, sizeof(reqBuf) - 1, 0);
    if (n <= 0) {
        closesocket(client);
        return;
    }
    reqBuf[n] = '\0';
    std::string req(reqBuf);
    bool isHead = req.compare(0, 5, "HEAD ") == 0;

    if (req.find("/subtitulo.srt") != std::string::npos) {
        if (g_selectedSub.empty()) SendHttpError(client, 404, "Not Found");
        else ServeFileResponse(client, g_selectedSub, "text/srt; charset=utf-8",
            "transferMode.dlna.org: Background\r\n", req, isHead);
    } else if (req.find("/video") != std::string::npos) {
        std::string localIp = GetLocalIPForTarget("8.8.8.8");
        std::string extra =
            "transferMode.dlna.org: Streaming\r\n"
            "contentFeatures.dlna.org: DLNA.ORG_OP=01;DLNA.ORG_CI=0;DLNA.ORG_FLAGS=01700000000000000000000000000000\r\n";
        if (!g_selectedSub.empty())
            extra += "CaptionInfo.sec: http://" + localIp + ":" + std::to_string(g_httpPort) + "/subtitulo.srt\r\n";
        ServeFileResponse(client, g_selectedVideo, "video/mp4", extra, req, isHead);
    } else {
        SendHttpError(client, 404, "Not Found");
    }
    closesocket(client);
}

static void HttpMediaServerThread() {
    SOCKET serverSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (serverSock == INVALID_SOCKET) return;
    int opt = 1;
    setsockopt(serverSock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(static_cast<u_short>(g_httpPort));
    if (bind(serverSock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        listen(serverSock, 8) != 0) {
        closesocket(serverSock);
        return;
    }

    while (g_serverRunning) {
        SOCKET client = accept(serverSock, nullptr, nullptr);
        if (client == INVALID_SOCKET) {
            if (!g_serverRunning) break;
            continue;
        }
        std::thread(HandleHttpClient, client).detach();
    }
    closesocket(serverSock);
}

static void SendSoapAction(const TvDevice& dev, const std::string& action, const std::string& innerXml) {
    const std::string service = "urn:schemas-upnp-org:service:AVTransport:1";
    std::string soap =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
        "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
        "<s:Body><u:" + action + " xmlns:u=\"" + service + "\">" +
        innerXml + "</u:" + action + "></s:Body></s:Envelope>";
    std::string headers =
        "Content-Type: text/xml; charset=\"utf-8\"\r\n"
        "SOAPACTION: \"" + service + "#" + action + "\"\r\n";
    HttpRequest(dev.ip, dev.port, "POST", dev.controlUrl, headers, soap);
}

static bool GetSelectedDevice(TvDevice& outDev) {
    int idx = static_cast<int>(SendMessageW(hListTv, LB_GETCURSEL, 0, 0));
    if (idx < 0 || idx >= static_cast<int>(g_devices.size())) return false;
    outDev = g_devices[static_cast<size_t>(idx)];
    return true;
}

static void StartCast() {
    if (g_selectedVideo.empty()) {
        SetStatus(L"Primero elegí un archivo de video.");
        return;
    }
    TvDevice dev;
    if (!GetSelectedDevice(dev)) {
        SetStatus(L"Seleccioná un televisor de la lista primero.");
        return;
    }
    SetStatus(L"Enviando video a " + dev.friendlyName + L"...");
    std::string localIp = GetLocalIPForTarget(dev.ip);
    if (localIp == "127.0.0.1") {
        SetStatus(L"No se pudo determinar la IP local de la red.");
        return;
    }
    std::string baseUrl = "http://" + localIp + ":" + std::to_string(g_httpPort);
    std::string videoUrl = baseUrl + "/video.mp4";
    std::string subUrl = baseUrl + "/subtitulo.srt";

    std::string didl =
        "<DIDL-Lite xmlns=\"urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/\" "
        "xmlns:dc=\"http://purl.org/dc/elements/1.1/\" "
        "xmlns:upnp=\"urn:schemas-upnp-org:metadata-1-0/upnp/\" "
        "xmlns:sec=\"http://www.sec.co.kr/\">"
        "<item id=\"0\" parentID=\"-1\" restricted=\"1\">"
        "<dc:title>Video Stream</dc:title>"
        "<upnp:class>object.item.videoItem</upnp:class>"
        "<res protocolInfo=\"http-get:*:video/mp4:DLNA.ORG_OP=01;DLNA.ORG_CI=0\">" +
        XmlEscape(videoUrl) + "</res>";
    if (!g_selectedSub.empty()) {
        didl += "<res protocolInfo=\"http-get:*:text/srt:*\">" + XmlEscape(subUrl) + "</res>"
            "<sec:CaptionInfoEx sec:type=\"srt\">" + XmlEscape(subUrl) + "</sec:CaptionInfoEx>";
    }
    didl += "</item></DIDL-Lite>";

    SendSoapAction(dev, "Stop", "");
    std::string setUri =
        "<InstanceID>0</InstanceID><CurrentURI>" + XmlEscape(videoUrl) +
        "</CurrentURI><CurrentURIMetaData>" + XmlEscape(didl) + "</CurrentURIMetaData>";
    SendSoapAction(dev, "SetAVTransportURI", setUri);
    SendSoapAction(dev, "Play", "<InstanceID>0</InstanceID><Speed>1</Speed>");
    SetStatus(L"Solicitud de transmisión enviada a " + dev.friendlyName +
        (g_selectedSub.empty() ? L"" : L" (con subtítulos)"));
}

static void ControlPlayback(const std::string& cmd) {
    TvDevice dev;
    if (!GetSelectedDevice(dev)) return;
    std::string body = "<InstanceID>0</InstanceID>";
    if (cmd == "Play") body += "<Speed>1</Speed>";
    SendSoapAction(dev, cmd, body);
}

static void SelectVideoFile(HWND hwnd) {
    wchar_t filePath[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd;
    ofn.lpstrFilter = L"Videos (*.mp4;*.mkv;*.avi;*.mov)\0*.mp4;*.mkv;*.avi;*.mov\0Todos los archivos (*.*)\0*.*\0";
    ofn.lpstrFile = filePath;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (GetOpenFileNameW(&ofn)) {
        g_selectedVideo = filePath;
        SetWindowTextW(hEditVideo, filePath);
        std::wstring autoSrt = g_selectedVideo;
        size_t dot = autoSrt.find_last_of(L'.');
        if (dot != std::wstring::npos) autoSrt = autoSrt.substr(0, dot) + L".srt";
        DWORD attr = GetFileAttributesW(autoSrt.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
            g_selectedSub = autoSrt;
            SetWindowTextW(hEditSub, autoSrt.c_str());
        } else {
            g_selectedSub.clear();
            SetWindowTextW(hEditSub, L"");
        }
        SetStatus(L"Video cargado. Listo para transmitir.");
    }
}

static void SelectSubFile(HWND hwnd) {
    wchar_t filePath[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd;
    ofn.lpstrFilter = L"Subtítulos (*.srt)\0*.srt\0Todos los archivos (*.*)\0*.*\0";
    ofn.lpstrFile = filePath;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (GetOpenFileNameW(&ofn)) {
        g_selectedSub = filePath;
        SetWindowTextW(hEditSub, filePath);
        SetStatus(L"Subtítulo .srt seleccionado.");
    }
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE:
        CreateWindowW(L"STATIC", L"1. Archivo de video:", WS_VISIBLE | WS_CHILD, 15, 12, 200, 20, hwnd, nullptr, nullptr, nullptr);
        hEditVideo = CreateWindowW(L"EDIT", L"", WS_VISIBLE | WS_CHILD | WS_BORDER | ES_AUTOHSCROLL | ES_READONLY, 15, 34, 340, 24, hwnd, reinterpret_cast<HMENU>(ID_EDIT_VIDEO), nullptr, nullptr);
        CreateWindowW(L"BUTTON", L"Elegir...", WS_VISIBLE | WS_CHILD, 365, 33, 90, 26, hwnd, reinterpret_cast<HMENU>(ID_BTN_VIDEO), nullptr, nullptr);
        CreateWindowW(L"STATIC", L"2. Subtítulos (.srt opcional):", WS_VISIBLE | WS_CHILD, 15, 68, 440, 20, hwnd, nullptr, nullptr, nullptr);
        hEditSub = CreateWindowW(L"EDIT", L"", WS_VISIBLE | WS_CHILD | WS_BORDER | ES_AUTOHSCROLL | ES_READONLY, 15, 90, 340, 24, hwnd, reinterpret_cast<HMENU>(ID_EDIT_SUB), nullptr, nullptr);
        CreateWindowW(L"BUTTON", L"Elegir .srt", WS_VISIBLE | WS_CHILD, 365, 89, 90, 26, hwnd, reinterpret_cast<HMENU>(ID_BTN_SUB), nullptr, nullptr);
        CreateWindowW(L"STATIC", L"3. Seleccioná tu televisor en la red:", WS_VISIBLE | WS_CHILD, 15, 126, 250, 20, hwnd, nullptr, nullptr, nullptr);
        CreateWindowW(L"BUTTON", L"Actualizar lista", WS_VISIBLE | WS_CHILD, 345, 123, 110, 24, hwnd, reinterpret_cast<HMENU>(ID_BTN_SCAN), nullptr, nullptr);
        hListTv = CreateWindowW(L"LISTBOX", L"", WS_VISIBLE | WS_CHILD | WS_BORDER | LBS_NOTIFY | WS_VSCROLL, 15, 150, 440, 100, hwnd, reinterpret_cast<HMENU>(ID_LIST_TV), nullptr, nullptr);
        CreateWindowW(L"BUTTON", L"Transmitir", WS_VISIBLE | WS_CHILD, 15, 262, 140, 32, hwnd, reinterpret_cast<HMENU>(ID_BTN_PLAY), nullptr, nullptr);
        CreateWindowW(L"BUTTON", L"Pausar", WS_VISIBLE | WS_CHILD, 165, 262, 140, 32, hwnd, reinterpret_cast<HMENU>(ID_BTN_PAUSE), nullptr, nullptr);
        CreateWindowW(L"BUTTON", L"Detener", WS_VISIBLE | WS_CHILD, 315, 262, 140, 32, hwnd, reinterpret_cast<HMENU>(ID_BTN_STOP), nullptr, nullptr);
        hStatus = CreateWindowW(L"STATIC", L"Iniciando búsqueda de dispositivos...", WS_VISIBLE | WS_CHILD, 15, 305, 440, 22, hwnd, reinterpret_cast<HMENU>(ID_STATUS), nullptr, nullptr);
        std::thread(ScanTvDevices).detach();
        return 0;

    case WM_COMMAND: {
        int id = LOWORD(wParam);
        if (id == ID_BTN_VIDEO) SelectVideoFile(hwnd);
        else if (id == ID_BTN_SUB) SelectSubFile(hwnd);
        else if (id == ID_BTN_SCAN) std::thread(ScanTvDevices).detach();
        else if (id == ID_BTN_PLAY) std::thread(StartCast).detach();
        else if (id == ID_BTN_PAUSE) std::thread(ControlPlayback, "Pause").detach();
        else if (id == ID_BTN_STOP) std::thread(ControlPlayback, "Stop").detach();
        return 0;
    }
    case WM_DESTROY:
        g_serverRunning = false;
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPSTR, int nCmdShow) {
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        MessageBoxW(nullptr, L"No se pudo inicializar Winsock.", L"DLNA Streamer", MB_ICONERROR);
        return 1;
    }

    g_serverRunning = true;
    std::thread(HttpMediaServerThread).detach();

    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"LiteDLNAStreamer";
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON));
    if (!RegisterClassW(&wc)) {
        g_serverRunning = false;
        WSACleanup();
        return 1;
    }

    HWND hwnd = CreateWindowW(L"LiteDLNAStreamer", L"DLNA Direct Streamer",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, 485, 375, nullptr, nullptr, hInst, nullptr);
    if (!hwnd) {
        g_serverRunning = false;
        WSACleanup();
        return 1;
    }
    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    MSG msg{};
    BOOL result;
    while ((result = GetMessageW(&msg, nullptr, 0, 0)) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_serverRunning = false;
    WSACleanup();
    return static_cast<int>(msg.wParam);
}
