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

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "comdlg32.lib")

#define IDI_APP_ICON   1

// Controles UI
#define ID_BTN_VIDEO   101
#define ID_EDIT_VIDEO  102
#define ID_BTN_SUB     103
#define ID_EDIT_SUB    104
#define ID_BTN_SCAN    105
#define ID_LIST_TV     106
#define ID_BTN_PLAY    107
#define ID_BTN_PAUSE   108
#define ID_BTN_STOP    109
#define ID_STATUS      110

struct TvDevice {
    std::wstring friendlyName;
    std::wstring modelName;
    std::string ip;
    int port;
    std::string controlUrl;
};

HWND hEditVideo, hEditSub, hListTv, hStatus;
std::vector<TvDevice> g_devices;
std::wstring g_selectedVideo;
std::wstring g_selectedSub;
std::atomic<bool> g_serverRunning{false};
int g_httpPort = 8899;

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int size = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string res(size - 1, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &res[0], size, nullptr, nullptr);
    return res;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int size = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring res(size - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &res[0], size);
    return res;
}

void SetStatus(const std::wstring& msg) {
    SetWindowTextW(hStatus, msg.c_str());
}

std::string XmlEscape(const std::string& data) {
    std::string out;
    out.reserve(data.size());
    for (char c : data) {
        switch (c) {
            case '&':  out.append("&amp;"); break;
            case '\"': out.append("&quot;"); break;
            case '\'': out.append("&apos;"); break;
            case '<':  out.append("&lt;"); break;
            case '>':  out.append("&gt;"); break;
            default:   out.push_back(c); break;
        }
    }
    return out;
}

std::string GetLocalIPForTarget(const std::string& targetIp) {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in dest{};
    dest.sin_family = AF_INET;
    dest.sin_port = htons(80);
    inet_pton(AF_INET, targetIp.c_str(), &dest.sin_addr);
    connect(s, (sockaddr*)&dest, sizeof(dest));

    sockaddr_in local{};
    int len = sizeof(local);
    getsockname(s, (sockaddr*)&local, &len);
    char buf[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &local.sin_addr, buf, sizeof(buf));
    closesocket(s);
    return std::string(buf);
}

std::string HttpRequest(const std::string& ip, int port, const std::string& method,
                        const std::string& path, const std::string& headers, const std::string& body) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return "";

    DWORD timeout = 3000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&timeout, sizeof(timeout));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, ip.c_str(), &addr.sin_addr);

    if (connect(s, (sockaddr*)&addr, sizeof(addr)) != 0) {
        closesocket(s);
        return "";
    }

    std::ostringstream req;
    req << method << " " << path << " HTTP/1.1\r\n"
        << "Host: " << ip << ":" << port << "\r\n"
        << "Connection: close\r\n"
        << headers;
    if (!body.empty()) {
        req << "Content-Length: " << body.size() << "\r\n";
    }
    req << "\r\n" << body;

    std::string reqStr = req.str();
    send(s, reqStr.c_str(), (int)reqStr.size(), 0);

    std::string response;
    char buf[4096];
    int received;
    while ((received = recv(s, buf, sizeof(buf), 0)) > 0) {
        response.append(buf, received);
    }
    closesocket(s);
    return response;
}

std::string ExtractTag(const std::string& xml, const std::string& tag) {
    std::string open = "<" + tag + ">";
    std::string close = "</" + tag + ">";
    size_t p1 = xml.find(open);
    if (p1 == std::string::npos) return "";
    p1 += open.size();
    size_t p2 = xml.find(close, p1);
    if (p2 == std::string::npos) return "";
    return xml.substr(p1, p2 - p1);
}

bool ParseDeviceDescription(const std::string& locationUrl, TvDevice& outDev) {
    if (locationUrl.find("http://") != 0) return false;
    std::string rest = locationUrl.substr(7);
    size_t slash = rest.find('/');
    std::string hostPort = (slash == std::string::npos) ? rest : rest.substr(0, slash);
    std::string path = (slash == std::string::npos) ? "/" : rest.substr(slash);

    size_t colon = hostPort.find(':');
    outDev.ip = (colon == std::string::npos) ? hostPort : hostPort.substr(0, colon);
    outDev.port = (colon == std::string::npos) ? 80 : std::stoi(hostPort.substr(colon + 1));

    std::string resp = HttpRequest(outDev.ip, outDev.port, "GET", path, "", "");
    if (resp.empty()) return false;

    std::string friendly = ExtractTag(resp, "friendlyName");
    std::string model = ExtractTag(resp, "modelName");
    outDev.friendlyName = friendly.empty() ? L"Smart TV DLNA" : Utf8ToWide(friendly);
    outDev.modelName = Utf8ToWide(model);

    size_t avPos = resp.find("AVTransport");
    if (avPos == std::string::npos) return false;

    std::string sub = resp.substr(avPos);
    std::string ctrl = ExtractTag(sub, "controlURL");
    if (ctrl.empty()) return false;

    if (ctrl[0] != '/') ctrl = "/" + ctrl;
    outDev.controlUrl = ctrl;
    return true;
}

void ScanTvDevices() {
    SetStatus(L"Buscando dispositivos DLNA en la red local...");
    SendMessageW(hListTv, LB_RESETCONTENT, 0, 0);
    g_devices.clear();

    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    DWORD timeout = 2500;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout));

    sockaddr_in mcast{};
    mcast.sin_family = AF_INET;
    mcast.sin_port = htons(1900);
    inet_pton(AF_INET, "239.255.255.250", &mcast.sin_addr);

    const char* queries[2] = {
        "M-SEARCH * HTTP/1.1\r\n"
        "HOST: 239.255.255.250:1900\r\n"
        "MAN: \"ssdp:discover\"\r\n"
        "MX: 2\r\n"
        "ST: urn:schemas-upnp-org:service:AVTransport:1\r\n\r\n",

        "M-SEARCH * HTTP/1.1\r\n"
        "HOST: 239.255.255.250:1900\r\n"
        "MAN: \"ssdp:discover\"\r\n"
        "MX: 2\r\n"
        "ST: urn:schemas-upnp-org:device:MediaRenderer:1\r\n\r\n"
    };

    for (int i = 0; i < 2; i++) {
        sendto(s, queries[i], (int)strlen(queries[i]), 0, (sockaddr*)&mcast, sizeof(mcast));
    }

    std::vector<std::string> seenLocations;
    std::vector<std::string> seenControlUrls;
    char buf[4096];
    sockaddr_in sender{};
    int senderLen = sizeof(sender);

    while (true) {
        int len = recvfrom(s, buf, sizeof(buf) - 1, 0, (sockaddr*)&sender, &senderLen);
        if (len <= 0) break;
        buf[len] = '\0';
        std::string pkt(buf);

        std::string lower = pkt;
        std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
        size_t locPos = lower.find("location:");
        if (locPos != std::string::npos) {
            size_t start = locPos + 9;
            while (start < pkt.size() && (pkt[start] == ' ' || pkt[start] == '\t')) start++;
            size_t end = pkt.find("\r\n", start);
            std::string loc = pkt.substr(start, end - start);

            if (std::find(seenLocations.begin(), seenLocations.end(), loc) == seenLocations.end()) {
                seenLocations.push_back(loc);
                TvDevice dev;
                if (ParseDeviceDescription(loc, dev)) {
                    std::string uniqueKey = dev.ip + dev.controlUrl;
                    if (std::find(seenControlUrls.begin(), seenControlUrls.end(), uniqueKey) == seenControlUrls.end()) {
                        seenControlUrls.push_back(uniqueKey);
                        g_devices.push_back(dev);

                        std::wstring label = dev.friendlyName;
                        if (!dev.modelName.empty() && dev.modelName != dev.friendlyName) {
                            label += L" [" + dev.modelName + L"]";
                        }
                        label += L"  -  " + Utf8ToWide(dev.ip);
                        SendMessageW(hListTv, LB_ADDSTRING, 0, (LPARAM)label.c_str());
                    }
                }
            }
        }
    }
    closesocket(s);

    if (g_devices.empty()) {
        SetStatus(L"No se encontraron TVs. Verificá que la TV esté encendida en la misma red.");
    } else {
        SendMessageW(hListTv, LB_SETCURSEL, 0, 0);
        SetStatus(L"Seleccioná tu TV de la lista y presioná Transmitir.");
    }
}

void ServeFileResponse(SOCKET client, const std::wstring& filePath, const std::string& contentType,
                       const std::string& extraHeaders, const std::string& req, bool isHead) {
    std::ifstream file(filePath.c_str(), std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        std::string notFound = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        send(client, notFound.c_str(), (int)notFound.size(), 0);
        return;
    }

    long long fileSize = file.tellg();
    long long startByte = 0;
    long long endByte = fileSize - 1;
    bool hasRange = false;

    size_t rangePos = req.find("Range: bytes=");
    if (rangePos != std::string::npos) {
        hasRange = true;
        std::string rStr = req.substr(rangePos + 13);
        size_t dash = rStr.find('-');
        startByte = std::stoll(rStr.substr(0, dash));
        size_t eol = rStr.find("\r\n");
        std::string endStr = rStr.substr(dash + 1, eol - (dash + 1));
        if (!endStr.empty()) endByte = std::stoll(endStr);
    }

long long contentLength = (endByte - startByte) + 1;
std::ostringstream hdr;
if (hasRange) {
hdr << "HTTP/1.1 206 Partial Content\r\n"
<< "Content-Range: bytes " << startByte << "-" << endByte << "/" << fileSize << "\r\n";
} else {
hdr << "HTTP/1.1 200 OK\r\n";
}
hdr << "Content-Type: " << contentType << "\r\n"
<< "Accept-Ranges: bytes\r\n"
<< "Content-Length: " << contentLength << "\r\n"
<< extraHeaders
<< "Connection: close\r\n\r\n";
std::string hdrStr = hdr.str();
send(client, hdrStr.c_str(), (int)hdrStr.size(), 0);
if (!isHead) {
file.seekg(startByte);
const size_t CHUNK = 262144; // 256 KB
std::vector<char> buffer(CHUNK);
long long remaining = contentLength;
while (remaining > 0 && g_serverRunning) {
size_t toRead = (size_t)std::min((long long)CHUNK, remaining);
file.read(buffer.data(), toRead);
std::streamsize actuallyRead = file.gcount();
if (actuallyRead <= 0) break;
int sentTotal = 0;
while (sentTotal < actuallyRead) {
int s = send(client, buffer.data() + sentTotal, (int)actuallyRead - sentTotal, 0);
if (s <= 0) {
remaining = 0;
break;
}
sentTotal += s;
}
remaining -= actuallyRead;
}
}
}
void HttpMediaServerThread() {
SOCKET serverSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
int opt = 1;
setsockopt(serverSock, SOL_SOCKET, SO_REUSEADDR, (const char*)&opt, sizeof(opt));
sockaddr_in addr{};
addr.sin_family = AF_INET;
addr.sin_addr.s_addr = INADDR_ANY;
addr.sin_port = htons(g_httpPort);
if (bind(serverSock, (sockaddr*)&addr, sizeof(addr)) != 0) {
closesocket(serverSock);
return;
}
listen(serverSock, 8);
while (g_serverRunning) {
SOCKET client = accept(serverSock, nullptr, nullptr);
if (client == INVALID_SOCKET) continue;
std::thread([client]() {
    int flag = 1;
    setsockopt(client, IPPROTO_TCP, TCP_NODELAY, (char*)&flag, sizeof(flag));
    char reqBuf[4096];
int r = recv(client, reqBuf, sizeof(reqBuf) - 1, 0);
if (r <= 0) {
closesocket(client);
return;
}
reqBuf[r] = '\0';
std::string req(reqBuf);
bool isHead = (req.find("HEAD ") == 0);
if (req.find("/subtitulo.srt") != std::string::npos) {
ServeFileResponse(client, g_selectedSub, "text/srt; charset=utf-8",
"transferMode.dlna.org: Background\r\n", req, isHead);
} else if (req.find("/video") != std::string::npos) {
std::string localIp = GetLocalIPForTarget("8.8.8.8");
std::string extra =
"transferMode.dlna.org: Streaming\r\n"
"contentFeatures.dlna.org: DLNA.ORG_OP=01;DLNA.ORG_CI=0;DLNA.ORG_FLAGS=01700000000000000000000000000000\r\n";
if (!g_selectedSub.empty()) {
extra += "CaptionInfo.sec: http://" + localIp + ":" + std::to_string(g_httpPort) + "/subtitulo.srt\r\n";
}
ServeFileResponse(client, g_selectedVideo, "video/mp4", extra, req, isHead);
}
closesocket(client);
}).detach();
}
closesocket(serverSock);
}
void SendSoapAction(const TvDevice& dev, const std::string& action, const std::string& innerXml) {
void SendSoapAction(const TvDevice& dev, const std::string& action, const std::string& innerXml) {
    std::string soap =
        R"XML(<?xml version="1.0" encoding="utf-8"?>)XML"
        R"XML(<s:Envelope xmlns:s="http://xmlsoap.org" s:encodingStyle="http://xmlsoap.org">)XML"
        R"XML(<s:Body><u:)XML" + action + R"XML( xmlns:u="urn:schemas-upnp-org:service:AVTransport:1"><InstanceID>0</InstanceID>)XML" +
        innerXml +
        R"XML(</u:)XML" + action + R"XML(></s:Body></s:Envelope>)XML";

    std::string headers =
        "Content-Type: text/xml; charset=\"utf-8\"\r\n"
        "SOAPACTION: \"urn:schemas-upnp-org:service:AVTransport:1#" + action + "\"\r\n";

    HttpRequest(dev.ip, dev.port, "POST", dev.controlUrl, headers, soap);
}

if (idx < 0 || idx >= (int)g_devices.size()) return false;
outDev = g_devices[idx];
return true;
}
void StartCast() {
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
std::string baseUrl = "http://" + localIp + ":" + std::to_string(g_httpPort);
std::string videoUrl = baseUrl + "/video.mp4";
std::string subUrl = baseUrl + "/subtitulo.srt";
std::ostringstream didl;
didl << "<DIDL-Lite xmlns="urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/" "
std::string didl =
    R"XML(<DIDL-Lite xmlns="urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/" xmlns:dc="http://purl.org" xmlns:upnp="urn:schemas-upnp-org:metadata-1-0/upnp/" xmlns:sec="http://sec.co.kr">)XML"
    R"XML(<item id="0" parentID="-1" restricted="1"><dc:title>Video Stream</dc:title><upnp:class>object.item.videoItem</upnp:class>)XML"
    R"XML(<res protocolInfo="http-get:*:video/mp4:DLNA.ORG_OP=01;DLNA.ORG_CI=0">)XML" + videoUrl + R"XML(</res>)XML";

if (!g_selectedSub.empty()) {
    didl += R"XML(<res protocolInfo="http-get:*:text/srt:*">)XML" + subUrl + R"XML(</res>)XML";
    didl += R"XML(<sec:CaptionInfoEx sec:type="srt">)XML" + subUrl + R"XML(</sec:CaptionInfoEx>)XML";
}
didl += R"XML(</item></DIDL-Lite>)XML";

std::string escapedMeta = XmlEscape(didl);

SendSoapAction(dev, "Stop", "");
SendSoapAction(dev, "SetAVTransportURI",
               R"XML(<CurrentURI>)XML" + videoUrl + R"XML(</CurrentURI><CurrentURIMetaData>)XML" + escapedMeta + R"XML(</CurrentURIMetaData>)XML");
SendSoapAction(dev, "Play", R"XML(<Speed>1</Speed>)XML");

else SendSoapAction(dev, cmd, "");
}
}
void SelectVideoFile(HWND hwnd) {
wchar_t filePath[MAX_PATH] = {0};
OPENFILENAMEW ofn{};
ofn.lStructSize = sizeof(ofn);
ofn.hwndOwner = hwnd;
ofn.lpstrFilter = L"Videos (.mp4;.mkv;.avi;.mov)\0*.mp4;.mkv;.avi;.mov\0Todos (.)\0.*\0";
ofn.lpstrFile = filePath;
ofn.nMaxFile = MAX_PATH;
ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
if (GetOpenFileNameW(&ofn)) {
g_selectedVideo = filePath;
SetWindowTextW(hEditVideo, filePath);
std::wstring autoSrt = g_selectedVideo;
size_t dot = autoSrt.find_last_of(L'.');
if (dot != std::wstring::npos) {
autoSrt = autoSrt.substr(0, dot) + L".srt";
DWORD attr = GetFileAttributesW(autoSrt.c_str());
if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
g_selectedSub = autoSrt;
SetWindowTextW(hEditSub, autoSrt.c_str());
} else {
g_selectedSub.clear();
SetWindowTextW(hEditSub, L"");
}
}
SetStatus(L"Video cargado. Listo para transmitir.");
}
}
void SelectSubFile(HWND hwnd) {
wchar_t filePath[MAX_PATH] = {0};
OPENFILENAMEW ofn{};
ofn.lStructSize = sizeof(ofn);
ofn.hwndOwner = hwnd;
ofn.lpstrFilter = L"Subtítulos (.srt)\0.srt\0Todos (.)\0*.*\0";
ofn.lpstrFile = filePath;
ofn.nMaxFile = MAX_PATH;
ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
if (GetOpenFileNameW(&ofn)) {
g_selectedSub = filePath;
SetWindowTextW(hEditSub, filePath);
SetStatus(L"Subtítulo .srt seleccionado.");
}
}
LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
switch (msg) {
case WM_CREATE: {
CreateWindowW(L"STATIC", L"1. Archivo de video:", WS_VISIBLE | WS_CHILD, 15, 12, 200, 20, hwnd, nullptr, nullptr, nullptr);
hEditVideo = CreateWindowW(L"EDIT", L"", WS_VISIBLE | WS_CHILD | WS_BORDER | ES_AUTOHSCROLL | ES_READONLY,
15, 34, 340, 24, hwnd, (HMENU)ID_EDIT_VIDEO, nullptr, nullptr);
CreateWindowW(L"BUTTON", L"Elegir...", WS_VISIBLE | WS_CHILD, 365, 33, 90, 26, hwnd, (HMENU)ID_BTN_VIDEO, nullptr, nullptr);
CreateWindowW(L"STATIC", L"2. Subtítulos (.srt opcional - auto-detecta si tiene el mismo nombre):", WS_VISIBLE | WS_CHILD, 15, 68, 440, 20, hwnd, nullptr, nullptr, nullptr);
hEditSub = CreateWindowW(L"EDIT", L"", WS_VISIBLE | WS_CHILD | WS_BORDER | ES_AUTOHSCROLL | ES_READONLY,
15, 90, 340, 24, hwnd, (HMENU)ID_EDIT_SUB, nullptr, nullptr);
CreateWindowW(L"BUTTON", L"Elegir .srt", WS_VISIBLE | WS_CHILD, 365, 89, 90, 26, hwnd, (HMENU)ID_BTN_SUB, nullptr, nullptr);
CreateWindowW(L"STATIC", L"3. Seleccioná tu televisor en la red:", WS_VISIBLE | WS_CHILD, 15, 126, 250, 20, hwnd, nullptr, nullptr, nullptr);
CreateWindowW(L"BUTTON", L"Actualizar lista", WS_VISIBLE | WS_CHILD, 345, 123, 110, 24, hwnd, (HMENU)ID_BTN_SCAN, nullptr, nullptr);
hListTv = CreateWindowW(L"LISTBOX", L"", WS_VISIBLE | WS_CHILD | WS_BORDER | LBS_NOTIFY | WS_VSCROLL,
15, 150, 440, 100, hwnd, (HMENU)ID_LIST_TV, nullptr, nullptr);
CreateWindowW(L"BUTTON", L"Transmitir", WS_VISIBLE | WS_CHILD, 15, 262, 140, 32, hwnd, (HMENU)ID_BTN_PLAY, nullptr, nullptr);
CreateWindowW(L"BUTTON", L"Pausar", WS_VISIBLE | WS_CHILD, 165, 262, 140, 32, hwnd, (HMENU)ID_BTN_PAUSE, nullptr, nullptr);
CreateWindowW(L"BUTTON", L"Detener", WS_VISIBLE | WS_CHILD, 315, 262, 140, 32, hwnd, (HMENU)ID_BTN_STOP, nullptr, nullptr);
hStatus = CreateWindowW(L"STATIC", L"Iniciando búsqueda de dispositivos...", WS_VISIBLE | WS_CHILD,
15, 305, 440, 22, hwnd, (HMENU)ID_STATUS, nullptr, nullptr);
std::thread(ScanTvDevices).detach();
break;
}
case WM_COMMAND: {
int id = LOWORD(wParam);
if (id == ID_BTN_VIDEO) SelectVideoFile(hwnd);
else if (id == ID_BTN_SUB) SelectSubFile(hwnd);
else if (id == ID_BTN_SCAN) std::thread(ScanTvDevices).detach();
else if (id == ID_BTN_PLAY) std::thread(StartCast).detach();
else if (id == ID_BTN_PAUSE) std::thread(ControlPlayback, "Pause").detach();
else if (id == ID_BTN_STOP) std::thread(ControlPlayback, "Stop").detach();
break;
}
case WM_DESTROY:
g_serverRunning = false;
PostQuitMessage(0);
break;
default:
return DefWindowProcW(hwnd, msg, wParam, lParam);
}
return 0;
}
int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPSTR, int nCmdShow) {
WSADATA wsa;
WSAStartup(MAKEWORD(2, 2), &wsa);
g_serverRunning = true;
std::thread(HttpMediaServerThread).detach();
WNDCLASSW wc{};
wc.lpfnWndProc = WndProc;
wc.hInstance = hInst;
wc.lpszClassName = L"LiteDLNAStreamer";
wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON));
RegisterClassW(&wc);
HWND hwnd = CreateWindowW(L"LiteDLNAStreamer", L"DLNA Direct Streamer",
WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
CW_USEDEFAULT, CW_USEDEFAULT, 485, 375, nullptr, nullptr, hInst, nullptr);
ShowWindow(hwnd, nCmdShow);
UpdateWindow(hwnd);
MSG msg;
while (GetMessageW(&msg, nullptr, 0, 0)) {
TranslateMessage(&msg);
DispatchMessageW(&msg);
}
WSACleanup();
return 0;
}
