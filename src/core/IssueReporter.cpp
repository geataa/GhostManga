#include "core/IssueReporter.h"
#include "core/FileIo.h"
#include "core/Json.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Utf8.h"
#include "net/HttpClient.h"

#include <windows.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <deque>
#include <mutex>
#include <sstream>

namespace gm::diag {
namespace {

constexpr size_t kMaxTraceEntries = 120;
constexpr LONGLONG kMaxSingleLogBytes = 8 * 1024 * 1024; // 8 MB ustunde ayni dosya icinde en eski bloklar kirpilir
constexpr size_t kTrimTargetBytes = 6 * 1024 * 1024;

std::mutex g_traceMu;
std::deque<RestTraceEntry> g_traces;
std::mutex g_fileMu;

std::string ToLowerAscii(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

std::string TrimAscii(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (unsigned char)s[a] <= ' ') ++a;
    while (b > a && (unsigned char)s[b - 1] <= ' ') --b;
    return s.substr(a, b - a);
}

int64_t NowEpochMs() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER uli{};
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    return (int64_t)((uli.QuadPart - 116444736000000000ULL) / 10000ULL);
}

std::string CurrentTimeShort() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[32];
    snprintf(buf, sizeof(buf), "%02u:%02u:%02u.%03u", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return buf;
}

void MakeTimestampAndId(std::string& outTimestamp, std::string& outId) {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    TIME_ZONE_INFORMATION tzi{};
    const DWORD tzRes = GetTimeZoneInformation(&tzi);
    LONG biasMin = tzi.Bias;
    if (tzRes == TIME_ZONE_ID_DAYLIGHT) biasMin += tzi.DaylightBias;
    else if (tzRes == TIME_ZONE_ID_STANDARD) biasMin += tzi.StandardBias;
    const int offsetTotalMin = (int)(-biasMin);
    const char sign = offsetTotalMin >= 0 ? '+' : '-';
    const int absMin = offsetTotalMin >= 0 ? offsetTotalMin : -offsetTotalMin;

    char tsBuf[64];
    snprintf(tsBuf, sizeof(tsBuf), "%04u-%02u-%02u %02u:%02u:%02u (UTC%c%02d:%02d)",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
             sign, absMin / 60, absMin % 60);
    outTimestamp = tsBuf;

    char idBuf[48];
    snprintf(idBuf, sizeof(idBuf), "%04u%02u%02u-%02u%02u%02u-%03u",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    outId = idBuf;
}

std::string ExtractHostLower(const std::string& rawUrl) {
    std::string url = rawUrl;
    if (url.rfind("//", 0) == 0) url = "https:" + url;
    const size_t scheme = url.find("://");
    if (scheme == std::string::npos) return {};
    const size_t start = scheme + 3;
    size_t end = url.find_first_of("/:?#", start);
    if (end == std::string::npos) end = url.size();
    return ToLowerAscii(url.substr(start, end - start));
}

std::string RootDomain(const std::string& host) {
    if (host.empty()) return {};
    const size_t lastDot = host.rfind('.');
    if (lastDot == std::string::npos || lastDot == 0) return host;
    const size_t prevDot = host.rfind('.', lastDot - 1);
    if (prevDot == std::string::npos) return host;
    return host.substr(prevDot + 1);
}

std::string TruncateUtf8Safe(const std::string& s, size_t maxBytes) {
    if (s.size() <= maxBytes) return s;
    size_t cut = maxBytes;
    while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) {
        --cut;
    }
    return s.substr(0, cut) + "...";
}

std::string CollapseWhitespace(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    bool prevSpace = true;
    for (unsigned char c : s) {
        if (c <= ' ') {
            if (!prevSpace) {
                out.push_back(' ');
                prevSpace = true;
            }
        } else {
            out.push_back((char)c);
            prevSpace = false;
        }
    }
    if (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

void EraseTagBlocksCaseInsensitive(std::string& html, const char* openTag, const char* closeTag) {
    const std::string openL = ToLowerAscii(openTag);
    const std::string closeL = ToLowerAscii(closeTag);
    size_t searchPos = 0;
    while (searchPos < html.size()) {
        std::string lower = ToLowerAscii(html);
        const size_t p0 = lower.find(openL, searchPos);
        if (p0 == std::string::npos) break;
        const size_t p1 = lower.find(closeL, p0 + openL.size());
        if (p1 == std::string::npos) {
            html.erase(p0);
            break;
        }
        html.erase(p0, (p1 + closeL.size()) - p0);
        searchPos = p0;
    }
}

std::string StripHtmlForDiagnostic(const std::string& rawHtml) {
    std::string chunk = rawHtml.substr(0, std::min<size_t>(rawHtml.size(), 16384));
    std::string lower = ToLowerAscii(chunk);
    std::string title;
    const size_t t0 = lower.find("<title");
    if (t0 != std::string::npos) {
        const size_t gt = chunk.find('>', t0);
        const size_t t1 = lower.find("</title>", gt == std::string::npos ? t0 : gt);
        if (gt != std::string::npos && t1 != std::string::npos && t1 > gt + 1) {
            title = CollapseWhitespace(chunk.substr(gt + 1, t1 - (gt + 1)));
        }
    }

    EraseTagBlocksCaseInsensitive(chunk, "<script", "</script>");
    EraseTagBlocksCaseInsensitive(chunk, "<style", "</style>");
    EraseTagBlocksCaseInsensitive(chunk, "<svg", "</svg>");
    EraseTagBlocksCaseInsensitive(chunk, "<!--", "-->");

    std::string text;
    text.reserve(chunk.size());
    bool inTag = false;
    for (char c : chunk) {
        if (c == '<') {
            inTag = true;
            text.push_back(' ');
        } else if (c == '>') {
            inTag = false;
            text.push_back(' ');
        } else if (!inTag) {
            text.push_back(c);
        }
    }
    std::string clean = CollapseWhitespace(text);
    if (!title.empty()) {
        if (clean.find(title) == 0) return "[Title: " + title + "] " + TrimAscii(clean.substr(title.size()));
        return "[Title: " + title + "] " + clean;
    }
    return clean;
}

std::string RedactSensitiveJsonFields(std::string text) {
    static const char* kKeys[] = {
        "\"token\"", "\"access_token\"", "\"refresh_token\"", "\"api_key\"",
        "\"apikey\"", "\"authorization\"", "\"cookie\"", "\"set-cookie\"", "\"password\"", "\"secret\""
    };
    std::string lower = ToLowerAscii(text);
    for (const char* key : kKeys) {
        size_t pos = 0;
        const std::string kL(key);
        while ((pos = lower.find(kL, pos)) != std::string::npos) {
            size_t colon = text.find(':', pos + kL.size());
            if (colon != std::string::npos && colon - (pos + kL.size()) <= 6) {
                size_t q1 = text.find('"', colon + 1);
                if (q1 != std::string::npos && q1 - colon <= 6) {
                    size_t q2 = text.find('"', q1 + 1);
                    if (q2 != std::string::npos) {
                        text.replace(q1 + 1, q2 - (q1 + 1), "***");
                        lower = ToLowerAscii(text);
                    }
                }
            }
            pos += kL.size();
        }
    }
    return text;
}

std::string UrlEncode(const std::string& value) {
    std::string out;
    out.reserve(value.size() * 2);
    static const char kHex[] = "0123456789ABCDEF";
    for (unsigned char c : value) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back((char)c);
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0F]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

std::wstring ReadEnvVar(const wchar_t* name) {
    wchar_t buf[512]{};
    const DWORD n = GetEnvironmentVariableW(name, buf, (DWORD)std::size(buf));
    if (n > 0 && n < std::size(buf)) return std::wstring(buf, n);
    return {};
}

std::string NormalizeRepoSlug(const std::wstring& rawRepo) {
    std::string slug = TrimAscii(ToUtf8(rawRepo));
    if (slug.empty()) return "geataa/GhostManga";
    const std::string prefix = "https://github.com/";
    if (ToLowerAscii(slug).rfind(prefix, 0) == 0) {
        slug = slug.substr(prefix.size());
    }
    while (!slug.empty() && slug.back() == '/') slug.pop_back();
    if (slug.size() > 4 && ToLowerAscii(slug.substr(slug.size() - 4)) == ".git") {
        slug.resize(slug.size() - 4);
    }
    if (slug.find('/') == std::string::npos) return "geataa/GhostManga";
    return slug;
}

} // namespace

IssueReporter& IssueReporter::Instance() {
    static IssueReporter s_inst;
    return s_inst;
}

std::wstring IssueReporter::ReportLogPath() {
    const std::wstring dir = paths::Join(paths::DataDir(), L"logs");
    paths::EnsureDir(dir);
    return paths::Join(dir, L"manga_error_reports.log");
}

std::string IssueReporter::RedactUrlSecrets(const std::string& url) {
    const size_t qPos = url.find('?');
    if (qPos == std::string::npos) return url;

    static const char* kSecretParams[] = {
        "token", "access_token", "api_key", "apikey", "key", "secret", "password", "auth", "sig", "signature"
    };
    std::string out = url.substr(0, qPos + 1);
    size_t pos = qPos + 1;
    while (pos < url.size()) {
        size_t amp = url.find('&', pos);
        if (amp == std::string::npos) amp = url.size();
        const std::string part = url.substr(pos, amp - pos);
        const size_t eq = part.find('=');
        if (eq != std::string::npos) {
            const std::string paramName = ToLowerAscii(part.substr(0, eq));
            bool secret = false;
            for (const char* sp : kSecretParams) {
                if (paramName == sp) { secret = true; break; }
            }
            if (secret) {
                out += part.substr(0, eq + 1) + "***";
            } else {
                out += part;
            }
        } else {
            out += part;
        }
        if (amp < url.size()) out.push_back('&');
        pos = amp + 1;
    }
    return out;
}

bool IssueReporter::IsBinaryPayload(const std::string& contentType, const std::string& url, const std::string& body) {
    const std::string ct = ToLowerAscii(contentType);
    if (ct.find("image/") != std::string::npos ||
        ct.find("video/") != std::string::npos ||
        ct.find("audio/") != std::string::npos ||
        ct.find("font/") != std::string::npos ||
        ct.find("application/octet-stream") != std::string::npos ||
        ct.find("application/zip") != std::string::npos ||
        ct.find("application/x-cbz") != std::string::npos ||
        ct.find("application/pdf") != std::string::npos ||
        ct.find("application/wasm") != std::string::npos) {
        return true;
    }

    if (body.size() >= 4) {
        const unsigned char b0 = (unsigned char)body[0];
        const unsigned char b1 = (unsigned char)body[1];
        const unsigned char b2 = (unsigned char)body[2];
        const unsigned char b3 = (unsigned char)body[3];
        // PNG, JPEG, GIF, ZIP/CBZ, PDF, BMP, RIFF/WEBP
        if (b0 == 0x89 && b1 == 'P' && b2 == 'N' && b3 == 'G') return true;
        if (b0 == 0xFF && b1 == 0xD8 && b2 == 0xFF) return true;
        if (b0 == 'G' && b1 == 'I' && b2 == 'F' && b3 == '8') return true;
        if (b0 == 'P' && b1 == 'K' && b2 == 0x03 && b3 == 0x04) return true;
        if (b0 == '%' && b1 == 'P' && b2 == 'D' && b3 == 'F') return true;
        if (b0 == 'B' && b1 == 'M' && body.size() > 32) {
            if (ct.empty() || ct.find("bmp") != std::string::npos) return true;
        }
        if (b0 == 'R' && b1 == 'I' && b2 == 'F' && b3 == 'F' && body.size() >= 12 &&
            body.compare(8, 4, "WEBP") == 0) {
            return true;
        }
        if (body.size() >= 12 && body.compare(4, 4, "ftyp") == 0) return true; // AVIF / HEIF / MP4
    }

    const size_t sampleLen = std::min<size_t>(body.size(), 512);
    if (sampleLen > 0) {
        size_t binaryCtrl = 0;
        for (size_t i = 0; i < sampleLen; ++i) {
            const unsigned char c = (unsigned char)body[i];
            if (c == 0) return true;
            if (c < 32 && c != '\r' && c != '\n' && c != '\t') ++binaryCtrl;
        }
        if (binaryCtrl * 12 > sampleLen) return true;
    }

    if (body.empty()) {
        const std::string u = ToLowerAscii(url);
        const size_t q = u.find('?');
        const std::string path = (q == std::string::npos) ? u : u.substr(0, q);
        for (const char* ext : { ".jpg", ".jpeg", ".png", ".webp", ".avif", ".gif", ".bmp", ".cbz", ".zip", ".woff2" }) {
            const size_t el = strlen(ext);
            if (path.size() >= el && path.compare(path.size() - el, el, ext) == 0) return true;
        }
    }
    return false;
}

std::string IssueReporter::SanitizeBodyPreview(const std::string& contentType, const std::string& body, size_t maxBytes) {
    if (body.empty()) return {};
    const std::string ct = ToLowerAscii(contentType);
    const std::string headLower = ToLowerAscii(body.substr(0, std::min<size_t>(body.size(), 256)));
    const bool looksHtml = ct.find("text/html") != std::string::npos ||
                           headLower.find("<!doctype html") != std::string::npos ||
                           headLower.find("<html") != std::string::npos ||
                           headLower.find("<head") != std::string::npos ||
                           headLower.find("<body") != std::string::npos;

    std::string cleaned = looksHtml
        ? StripHtmlForDiagnostic(body)
        : CollapseWhitespace(RedactSensitiveJsonFields(body.substr(0, std::min<size_t>(body.size(), maxBytes * 4))));
    return TruncateUtf8Safe(cleaned, maxBytes);
}

void IssueReporter::RecordHttpTrace(const std::string& method,
                                    const std::string& url,
                                    const std::string& finalUrl,
                                    const std::string& transport,
                                    int status,
                                    const std::string& contentType,
                                    const std::string& body,
                                    const std::string& errorOrChallenge,
                                    int durationMs) {
    const std::string host = ExtractHostLower(url);
    if (host == "api.github.com") return; // Rapor gonderiminin kendisini izleme

    RestTraceEntry e;
    e.epochMs = NowEpochMs();
    e.timeStr = CurrentTimeShort();
    e.durationMs = std::max(0, durationMs);
    e.isEngineEvent = false;
    e.transport = transport.empty() ? "WinHTTP" : transport;
    e.method = method.empty() ? "GET" : method;
    e.url = RedactUrlSecrets(url);
    if (!finalUrl.empty() && finalUrl != url) {
        e.finalUrl = RedactUrlSecrets(finalUrl);
    }
    e.host = host;
    e.status = status;
    e.contentType = CollapseWhitespace(contentType);
    e.responseBytes = body.size();
    e.isBinaryPayload = IsBinaryPayload(contentType, url, body);
    e.errorOrChallenge = CollapseWhitespace(errorOrChallenge);
    if (!e.isBinaryPayload && !body.empty()) {
        const size_t maxPreview = (status >= 400 || status == 0 || !e.errorOrChallenge.empty() ||
                                   ToLowerAscii(contentType).find("json") != std::string::npos)
            ? 440
            : 240;
        e.responsePreview = SanitizeBodyPreview(contentType, body, maxPreview);
    }

    std::lock_guard<std::mutex> lk(g_traceMu);
    if (g_traces.size() >= kMaxTraceEntries) {
        g_traces.pop_front();
    }
    g_traces.push_back(std::move(e));
}

void IssueReporter::RecordEngineEvent(const std::string& stage,
                                      const std::string& url,
                                      const std::string& detail) {
    RestTraceEntry e;
    e.epochMs = NowEpochMs();
    e.timeStr = CurrentTimeShort();
    e.isEngineEvent = true;
    e.transport = "Engine";
    e.method = stage;
    e.url = RedactUrlSecrets(url);
    e.host = ExtractHostLower(url);
    e.responsePreview = TruncateUtf8Safe(CollapseWhitespace(detail), 440);

    std::lock_guard<std::mutex> lk(g_traceMu);
    if (g_traces.size() >= kMaxTraceEntries) {
        g_traces.pop_front();
    }
    g_traces.push_back(std::move(e));
}

std::vector<RestTraceEntry> IssueReporter::GetRecentTraces() const {
    std::lock_guard<std::mutex> lk(g_traceMu);
    return std::vector<RestTraceEntry>(g_traces.begin(), g_traces.end());
}

void IssueReporter::ClearTraces() {
    std::lock_guard<std::mutex> lk(g_traceMu);
    g_traces.clear();
}

static std::string BuildRestDiagnosticsBlock(const IssueReportData& data,
                                             const std::vector<RestTraceEntry>& traces,
                                             size_t maxLines) {
    if (traces.empty()) {
        return "  (Henuz kayitli HTTP/REST istegi yok)\n";
    }

    const int64_t nowMs = NowEpochMs();
    const std::string mangaHost = ExtractHostLower(data.mangaUrl);
    const std::string chapHost = ExtractHostLower(data.chapterUrl);
    const std::string mangaRoot = RootDomain(mangaHost);
    const std::string chapRoot = RootDomain(chapHost);

    // Son 15 dakikadaki ilgili istekleri (veya ayni oturumdaki son 45 istegi) sec.
    // Basarili (200 OK) ikili resim isteklerini kalabalik yapmamasi icin tek satirda ozetle;
    // hatali resim isteklerini ve tum REST/JSON/HTML/Engine kayitlarini ayrintili yaz!
    std::vector<const RestTraceEntry*> selected;
    size_t omittedOkBinaryCount = 0;
    size_t omittedOkBinaryBytes = 0;

    const size_t startIdx = traces.size() > 60 ? (traces.size() - 60) : 0;
    for (size_t i = startIdx; i < traces.size(); ++i) {
        const auto& t = traces[i];
        if (nowMs - t.epochMs > 15 * 60 * 1000LL) continue;

        const std::string tRoot = RootDomain(t.host);
        const bool sameDomain = (!mangaRoot.empty() && tRoot == mangaRoot) ||
                                (!chapRoot.empty() && tRoot == chapRoot) ||
                                (mangaRoot.empty() && chapRoot.empty());
        const bool recentWindow = (nowMs - t.epochMs <= 120 * 1000LL); // Son 2 dk icindeki CDN vb. yan alan adlari
        if (!sameDomain && !recentWindow) continue;

        const bool okBinary = !t.isEngineEvent && t.isBinaryPayload &&
                              t.status >= 200 && t.status < 300 && t.errorOrChallenge.empty();
        if (okBinary) {
            ++omittedOkBinaryCount;
            omittedOkBinaryBytes += t.responseBytes;
            continue;
        }
        selected.push_back(&t);
    }

    if (selected.size() > maxLines) {
        selected.erase(selected.begin(), selected.begin() + (selected.size() - maxLines));
    }

    std::ostringstream oss;
    for (const RestTraceEntry* pt : selected) {
        const RestTraceEntry& t = *pt;
        if (t.isEngineEvent) {
            oss << "  [" << t.timeStr << "] [Engine:" << t.method << "]";
            if (!t.url.empty()) oss << " " << t.url;
            if (!t.responsePreview.empty()) oss << "\n    -> " << t.responsePreview;
            oss << "\n";
            continue;
        }

        oss << "  [" << t.timeStr << "] " << t.method << " " << t.url << "\n";
        if (!t.finalUrl.empty()) {
            oss << "    -> Redirected: " << t.finalUrl << "\n";
        }
        oss << "    -> HTTP " << t.status << " | " << t.transport
            << " | " << (t.contentType.empty() ? "unknown-type" : t.contentType)
            << " | " << t.responseBytes << " bytes | " << t.durationMs << " ms";
        if (t.isBinaryPayload) {
            oss << " | [BINARY/FILE payload omitted]";
        }
        if (!t.errorOrChallenge.empty()) {
            oss << " | Error/Guard: " << t.errorOrChallenge;
        }
        oss << "\n";
        if (!t.isBinaryPayload && !t.responsePreview.empty()) {
            oss << "    -> Response: " << t.responsePreview << "\n";
        }
    }

    if (omittedOkBinaryCount > 0) {
        oss << "  (+" << omittedOkBinaryCount
            << " basarili 200 OK resim/dosya istegi log kalabaligini onlemek icin ozetlendi; toplam "
            << omittedOkBinaryBytes << " bayt)\n";
    }
    if (selected.empty() && omittedOkBinaryCount == 0) {
        oss << "  (Bu manga/bolum icin kayitli basarisiz veya metin tabanli REST istegi bulunamadi)\n";
    }
    return oss.str();
}

std::string IssueReporter::FormatGithubTitle(const IssueReportData& data) const {
    const std::string mirror = data.mirrorName.empty() ? "Local/Unknown" : data.mirrorName;
    const std::string title = data.mangaTitle.empty() ? "Manga" : ToUtf8(data.mangaTitle);
    const std::string chap = data.chapterTitle.empty() ? "" : (" - " + ToUtf8(data.chapterTitle));
    const std::string cat = data.category.empty() ? "Okuyucu Hatasi" : ToUtf8(data.category);
    return TruncateUtf8Safe("[Manga Report] [" + mirror + "] " + title + chap + " (" + cat + ")", 220);
}

std::string IssueReporter::FormatLocalEntry(const IssueReportData& data, std::string* outReportId) const {
    std::string ts, repId;
    MakeTimestampAndId(ts, repId);
    if (outReportId) *outReportId = repId;

    const auto traces = GetRecentTraces();
    const int missingPages = std::max(0, data.totalPages - data.loadedPages);

    std::ostringstream oss;
    oss << "================================================================================\n";
    oss << "[GHOSTMANGA ERROR REPORT #" << repId << "]\n";
    oss << "Timestamp      : " << ts << "\n";
    oss << "App Version    : GhostManga v1.0.2\n";
    oss << "Category       : " << (data.category.empty() ? "Sayfalar Yuklenmiyor / Eksik Sayfa" : ToUtf8(data.category)) << "\n";
    oss << "Manga Title    : " << (data.mangaTitle.empty() ? "(Bilinmiyor)" : ToUtf8(data.mangaTitle)) << "\n";
    oss << "Source (Mirror): " << (data.mirrorName.empty() ? "(Yerel / Bilinmiyor)" : data.mirrorName) << "\n";
    oss << "Manga URL      : " << (data.mangaUrl.empty() ? "-" : RedactUrlSecrets(data.mangaUrl)) << "\n";
    oss << "Chapter        : " << (data.chapterTitle.empty() ? "-" : ToUtf8(data.chapterTitle));
    if (data.chapterIndex >= 0 || data.totalChapters > 0) {
        oss << " (Index: " << data.chapterIndex << " / Total: " << data.totalChapters << ")";
    }
    oss << "\n";
    oss << "Chapter URL    : " << (data.chapterUrl.empty() ? "-" : RedactUrlSecrets(data.chapterUrl)) << "\n";
    oss << "Pages Status   : " << data.loadedPages << " / " << data.totalPages
        << " loaded (Missing/Pending: " << missingPages
        << ", Decode Failed: " << data.failedDecodePages
        << ", Active Page: " << data.currentPage << ")\n";
    oss << "Tab State      : loading=" << (data.tabLoading ? "true" : "false")
        << ", failed=" << (data.tabFailed ? "true" : "false");
    if (!data.tabStatus.empty()) {
        oss << ", status=\"" << CollapseWhitespace(ToUtf8(data.tabStatus)) << "\"";
    }
    oss << "\n";
    oss << "User Message   : " << (data.userNote.empty() ? "(Kullanici ek not girmedi)" : CollapseWhitespace(ToUtf8(data.userNote))) << "\n";
    oss << "--- Recent REST / HTTP / Engine Diagnostics (Binary & File Blobs Excluded) ---\n";
    oss << BuildRestDiagnosticsBlock(data, traces, 25);
    oss << "================================================================================\n\n";

    std::string normalized;
    const std::string raw = oss.str();
    normalized.reserve(raw.size() + 64);
    for (char c : raw) {
        if (c == '\n') normalized += "\r\n";
        else if (c != '\r') normalized.push_back(c);
    }
    return normalized;
}

std::string IssueReporter::FormatGithubMarkdown(const IssueReportData& data, const std::string& reportId) const {
    std::string ts, unusedId;
    MakeTimestampAndId(ts, unusedId);
    const std::string effectiveId = reportId.empty() ? unusedId : reportId;
    const auto traces = GetRecentTraces();
    const int missingPages = std::max(0, data.totalPages - data.loadedPages);

    std::ostringstream md;
    md << "### Manga Reader Error Report (`#" << effectiveId << "`)\n\n";
    md << "| Field | Value |\n";
    md << "|---|---|\n";
    md << "| **Timestamp** | `" << ts << "` |\n";
    md << "| **App Version** | `GhostManga v1.0.2` |\n";
    md << "| **Issue Category** | **" << (data.category.empty() ? "Pages Not Loading / Missing Pages" : ToUtf8(data.category)) << "** |\n";
    md << "| **Manga** | " << (data.mangaTitle.empty() ? "-" : ToUtf8(data.mangaTitle)) << " |\n";
    md << "| **Source (Mirror)** | `" << (data.mirrorName.empty() ? "Local/Unknown" : data.mirrorName) << "` |\n";
    md << "| **Manga URL** | " << (data.mangaUrl.empty() ? "-" : RedactUrlSecrets(data.mangaUrl)) << " |\n";
    md << "| **Chapter** | " << (data.chapterTitle.empty() ? "-" : ToUtf8(data.chapterTitle));
    if (data.chapterIndex >= 0 || data.totalChapters > 0) {
        md << " (`index " << data.chapterIndex << " / " << data.totalChapters << "`)";
    }
    md << " |\n";
    md << "| **Chapter URL** | " << (data.chapterUrl.empty() ? "-" : RedactUrlSecrets(data.chapterUrl)) << " |\n";
    md << "| **Pages Loaded** | `" << data.loadedPages << " / " << data.totalPages
       << "` (Missing: `" << missingPages << "`, Decode Failed: `" << data.failedDecodePages
       << "`, Current Page: `" << data.currentPage << "`) |\n";
    md << "| **Tab Status** | `loading=" << (data.tabLoading ? "true" : "false")
       << ", failed=" << (data.tabFailed ? "true" : "false") << "` "
       << (data.tabStatus.empty() ? "" : ("— " + CollapseWhitespace(ToUtf8(data.tabStatus)))) << " |\n\n";

    md << "#### User Description\n";
    if (data.userNote.empty()) {
        md << "_No additional comment entered._\n\n";
    } else {
        md << "> " << CollapseWhitespace(ToUtf8(data.userNote)) << "\n\n";
    }

    md << "#### Recent REST / HTTP / Engine Diagnostics _(Binary & Image File Payloads Excluded)_\n";
    md << "```text\n";
    md << BuildRestDiagnosticsBlock(data, traces, 22);
    md << "```\n";
    return md.str();
}

bool IssueReporter::SaveToLocalLog(const IssueReportData& data,
                                   std::string* outReportId,
                                   std::wstring* outPath) {
    std::string repId;
    const std::string entry = FormatLocalEntry(data, &repId);
    if (outReportId) *outReportId = repId;

    const std::wstring logPath = ReportLogPath();
    if (outPath) *outPath = logPath;

    std::lock_guard<std::mutex> lk(g_fileMu);

    // Tek dosya garantisi: 8 MB sinirini asarsa farkli dosyaya bolmek yerine
    // ayni tek dosya icinde en eski rapor bloklarini bastan kirp.
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(logPath.c_str(), GetFileExInfoStandard, &fad)) {
        LARGE_INTEGER sz{};
        sz.HighPart = (LONG)fad.nFileSizeHigh;
        sz.LowPart = fad.nFileSizeLow;
        if (sz.QuadPart >= kMaxSingleLogBytes) {
            std::string existing;
            if (fileio::ReadText(logPath, (size_t)sz.QuadPart + 1024, existing) == fileio::ReadResult::Ok &&
                existing.size() > kTrimTargetBytes) {
                size_t cut = existing.size() - kTrimTargetBytes;
                const size_t sep = existing.find("================================================================================", cut);
                if (sep != std::string::npos) cut = sep;
                fileio::WriteAtomic(logPath, existing.substr(cut));
            }
        }
    }

    HANDLE h = CreateFileW(logPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const BOOL ok = WriteFile(h, entry.data(), (DWORD)entry.size(), &written, nullptr);
    CloseHandle(h);
    return ok && written == (DWORD)entry.size();
}

void IssueReporter::AppendGithubLinkToLocalLog(const std::string& reportId, int issueNumber, const std::string& issueUrl) {
    if (issueUrl.empty()) return;
    const std::wstring logPath = ReportLogPath();
    std::ostringstream line;
    line << "[GHOSTMANGA REPORT #" << reportId << " -> GitHub Issue #" << issueNumber << "] " << issueUrl << "\r\n\r\n";
    const std::string u8 = line.str();

    std::lock_guard<std::mutex> lk(g_fileMu);
    HANDLE h = CreateFileW(logPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(h, u8.data(), (DWORD)u8.size(), &written, nullptr);
    CloseHandle(h);
}

GithubSubmitResult IssueReporter::SubmitToGithub(const IssueReportData& data,
                                                 const std::string& reportId,
                                                 const std::wstring& repoSlug,
                                                 const std::wstring& configuredToken) {
    GithubSubmitResult res;
    const std::string repo = NormalizeRepoSlug(repoSlug);
    const std::string title = FormatGithubTitle(data);
    res.markdownBody = FormatGithubMarkdown(data, reportId);

    // Tarayici yedek baglantisi (URL uzunluk sinirina uygun, tam metin ayrica panoya kopyalanabilir)
    const std::string compactBody = TruncateUtf8Safe(res.markdownBody, 4800);
    res.prefillUrl = "https://github.com/" + repo + "/issues/new?title=" + UrlEncode(title) + "&body=" + UrlEncode(compactBody);

    std::wstring wToken = configuredToken;
    while (!wToken.empty() && iswspace(wToken.front())) wToken.erase(wToken.begin());
    while (!wToken.empty() && iswspace(wToken.back())) wToken.pop_back();
    if (wToken.empty()) wToken = ReadEnvVar(L"GHOSTMANGA_GITHUB_TOKEN");
    if (wToken.empty()) wToken = ReadEnvVar(L"GITHUB_TOKEN");
    if (wToken.empty()) wToken = ReadEnvVar(L"GH_TOKEN");

    const std::string token = TrimAscii(ToUtf8(wToken));
    if (token.empty()) {
        return res; // Token ayarlanmamissa prefillUrl + pano yedegi kullanilir
    }

    res.usedApi = true;
    auto payload = json::Value::Obj();
    payload.Add("title", json::Value::Str(title));
    payload.Add("body", json::Value::Str(res.markdownBody));

    net::HttpClient client;
    net::HttpRequest req;
    req.method = "POST";
    req.url = "https://api.github.com/repos/" + repo + "/issues";
    req.timeoutMs = 20000;
    req.allowBrowserFallback = false;
    req.headers.push_back({ "Accept", "application/vnd.github+json" });
    req.headers.push_back({ "Authorization", "Bearer " + token });
    req.headers.push_back({ "X-GitHub-Api-Version", "2022-11-28" });
    req.headers.push_back({ "Content-Type", "application/json; charset=utf-8" });
    req.headers.push_back({ "User-Agent", "GhostManga-IssueReporter/1.0.2" });
    req.body = json::Dump(payload);

    const net::HttpResponse httpRes = client.Send(req);
    if (httpRes.status == 201) {
        json::Value parsed;
        if (json::Parse(httpRes.body, parsed, nullptr) && parsed.IsObject()) {
            if (const auto* urlVal = parsed.Get("html_url")) {
                res.issueUrl = urlVal->AsString();
            }
            if (const auto* numVal = parsed.Get("number")) {
                res.issueNumber = (int)numVal->AsInt();
            }
        }
        res.apiCreated = true;
        AppendGithubLinkToLocalLog(reportId, res.issueNumber, res.issueUrl);
    } else {
        res.error = "GitHub API HTTP " + std::to_string(httpRes.status);
        if (!httpRes.error.empty()) res.error += " (" + httpRes.error + ")";
        const std::string snippet = SanitizeBodyPreview("application/json", httpRes.body, 180);
        if (!snippet.empty()) res.error += ": " + snippet;
    }
    return res;
}

} // namespace gm::diag
