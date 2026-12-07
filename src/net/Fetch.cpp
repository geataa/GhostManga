#include "Fetch.h"
#include "ChallengeDetector.h"
#include "TransportRouter.h"
#include "browser/WebViewHost.h"
#include "core/IssueReporter.h"
#include "core/Log.h"
#include "core/Utf8.h"
#include <chrono>
#include <thread>

namespace gm::net {

static void ExtractHostAndPath(const std::string& url, std::string& host, std::string& path, bool& isSecure) {
    host.clear();
    path = "/";
    isSecure = false;

    if (url.rfind("//", 0) == 0) {
        ExtractHostAndPath("https:" + url, host, path, isSecure);
        return;
    }

    size_t schemePos = url.find("://");
    if (schemePos == std::string::npos) return;

    std::string scheme = url.substr(0, schemePos);
    for (char& c : scheme) c = (char)tolower((unsigned char)c);
    isSecure = (scheme == "https");

    size_t hostStart = schemePos + 3;
    size_t pathStart = url.find('/', hostStart);

    if (pathStart == std::string::npos) {
        host = url.substr(hostStart);
    } else {
        host = url.substr(hostStart, pathStart - hostStart);
        path = url.substr(pathStart);
    }

    size_t colon = host.find(':');
    if (colon != std::string::npos) {
        host = host.substr(0, colon);
    }
}

void RateLimiter::Acquire(const std::string& host, int minDelayMs) {
    if (minDelayMs <= 0 || host.empty()) return;

    std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    std::chrono::milliseconds sleepDuration(0);

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_lastRequest.find(host);
        if (it != m_lastRequest.end()) {
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - it->second);
            if (elapsed.count() < minDelayMs) {
                sleepDuration = std::chrono::milliseconds(minDelayMs) - elapsed;
            }
        }
        m_lastRequest[host] = now + sleepDuration;
    }

    if (sleepDuration.count() > 0) {
        std::this_thread::sleep_for(sleepDuration);
    }
}

Fetcher::Fetcher() {
    m_client.Init();
}

Fetcher& Fetcher::Instance() {
    static Fetcher s_instance;
    return s_instance;
}

HttpResponse Fetcher::Fetch(HttpRequest req, int minDelayMs) {
    req.url = NormalizeMirrorUrl(req.url);
    if (req.url.rfind("//", 0) == 0) {
        req.url = "https:" + req.url;
    }

    std::string host, path;
    bool isSecure = false;
    ExtractHostAndPath(req.url, host, path, isSecure);

    // Rate limiting per host
    if (!host.empty()) {
        m_limiter.Acquire(host, minDelayMs);
    }

    // 1. Check Transport Lane for this host
    TransportLane lane = TransportRouter::Instance().GetLane(host);
    if (req.allowBrowserFallback && lane == TransportLane::LaneC && browser::WebViewHost::Instance().IsAvailable()) {
        const auto t0 = std::chrono::steady_clock::now();
        HttpResponse bRes = browser::WebViewHost::Instance().Execute(req, false);
        const int durMs = (int)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        const auto browserChallenge = ChallengeDetector::Detect(bRes);
        if (bRes.success && !browserChallenge.NeedsBrowser() && !browserChallenge.isBlocked) {
            TransportRouter::Instance().RecordSuccess(host, TransportLane::LaneC);
            diag::IssueReporter::Instance().RecordHttpTrace(
                req.method, req.url, bRes.finalUrl, "WebView2-LaneC",
                bRes.status, bRes.GetHeader("content-type"), bRes.body, "", durMs);
            return bRes;
        }
        bRes.success = false;
        if (bRes.error.empty()) bRes.error = browserChallenge.reason.empty() ? "Tarayici kaynaga ulasamadi" : browserChallenge.reason;
        diag::IssueReporter::Instance().RecordHttpTrace(
            req.method, req.url, bRes.finalUrl, "WebView2-LaneC",
            bRes.status, bRes.GetHeader("content-type"), bRes.body, bRes.error, durMs);
        return bRes;
    }

    // Attach cookies from Jar if not already explicitly provided in headers
    bool hasCookieHeader = false;
    for (const auto& [k, v] : req.headers) {
        if (_stricmp(k.c_str(), "cookie") == 0) {
            hasCookieHeader = true;
            break;
        }
    }

    if (!hasCookieHeader && !host.empty()) {
        std::string cookieVal = m_jar.GetCookieHeader(host, path, isSecure);
        if (!cookieVal.empty()) {
            req.headers.push_back({ "Cookie", cookieVal });
        }
    }

    // Perform HTTP request via Lane A/B (WinHTTP)
    const auto winT0 = std::chrono::steady_clock::now();
    HttpResponse res = m_client.Send(req);
    const int winDurMs = (int)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - winT0).count();

    // 2. Bot protection check on the response
    ChallengeInfo cInfo = ChallengeDetector::Detect(res);
    {
        std::string errMeta = res.error;
        if (!cInfo.reason.empty()) {
            if (!errMeta.empty()) errMeta += "; ";
            errMeta += cInfo.reason;
        }
        const std::string srv = res.GetHeader("server");
        if ((res.status >= 400 || cInfo.isBlocked) && !srv.empty()) {
            if (!errMeta.empty()) errMeta += " ";
            errMeta += "(server=" + srv + ")";
        }
        diag::IssueReporter::Instance().RecordHttpTrace(
            req.method, req.url, res.finalUrl, "WinHTTP",
            res.status, res.GetHeader("content-type"), res.body, errMeta, winDurMs);
    }
    const bool nativeTransportFailure = !res.success &&
        (res.error.find("12175") != std::string::npos || res.error.find("12030") != std::string::npos);
    // Sources protected by Cloudflare/WAF often reject WinHTTP's TLS fingerprint
    // with 403/503 ("Access denied") while succeeding in a real Chromium session.
    // Let the app browser profile try once for any remote host; a 403 remains a
    // failure if Chromium is also denied.
    const bool isLocalHost = (host == "127.0.0.1" || host == "localhost" || host.empty());
    const bool sourceBrowserSession = !isLocalHost &&
        (cInfo.isBlocked || res.status == 403 || res.status == 503);
    if (req.allowBrowserFallback && (cInfo.NeedsBrowser() || nativeTransportFailure || sourceBrowserSession) && browser::WebViewHost::Instance().IsAvailable()) {
        log::Write(L"[Fetch] Challenge detected on '%s' (%s). Escalating to Lane C (WebView2)...",
                   FromUtf8(host).c_str(), FromUtf8(cInfo.reason).c_str());
        if (cInfo.NeedsBrowser()) TransportRouter::Instance().RecordChallenge(host, cInfo.reason);
        const auto wvT0 = std::chrono::steady_clock::now();
        HttpResponse bRes = browser::WebViewHost::Instance().Execute(req, false);
        const int wvDurMs = (int)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - wvT0).count();
        const auto browserChallenge = ChallengeDetector::Detect(bRes);
        if (bRes.success && !browserChallenge.NeedsBrowser() && !browserChallenge.isBlocked) {
            if (nativeTransportFailure) TransportRouter::Instance().RecordChallenge(host, "WinHTTP tasiyici uyumsuzlugu");
            if (sourceBrowserSession) TransportRouter::Instance().RecordChallenge(host, "Kaynak tarayici oturumu gerektiriyor");
            TransportRouter::Instance().RecordSuccess(host, TransportLane::LaneC);
            diag::IssueReporter::Instance().RecordHttpTrace(
                req.method, req.url, bRes.finalUrl, "WebView2-Fallback",
                bRes.status, bRes.GetHeader("content-type"), bRes.body, "", wvDurMs);
            return bRes;
        }
        bRes.success = false;
        if (bRes.error.empty()) bRes.error = browserChallenge.reason.empty() ? "Tarayici kaynaga ulasamadi" : browserChallenge.reason;
        diag::IssueReporter::Instance().RecordHttpTrace(
            req.method, req.url, bRes.finalUrl, "WebView2-Fallback",
            bRes.status, bRes.GetHeader("content-type"), bRes.body, bRes.error, wvDurMs);
        return bRes;
    } else if (res.success && !cInfo.isBlocked) {
        TransportRouter::Instance().RecordSuccess(host, TransportLane::LaneA);
    }

    // Save received cookies into Jar (blacklist filtered)
    std::string cookieHost = host;
    std::string cookiePath = path;
    if (!res.finalUrl.empty() && res.finalUrl != req.url) {
        std::string fHost, fPath;
        bool fSec = false;
        ExtractHostAndPath(res.finalUrl, fHost, fPath, fSec);
        if (!fHost.empty()) {
            cookieHost = fHost;
            cookiePath = fPath;
        }
    }
    if (!cookieHost.empty()) {
        for (const auto& sc : res.setCookies) {
            m_jar.SetCookie(cookieHost, cookiePath, sc);
        }
    }

    return res;
}

} // namespace gm::net
