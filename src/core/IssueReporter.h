#pragma once
//
// Manga Okuyucu Hata Bildirimi & Temizlenmis REST/HTTP Tani Gunlugu.
// - Resim / ikili dosya iceriklerini ve cerez/yetki sirlarini ASLA kaydetmez.
// - Tum yerel hata bildirimlerini TEK bir dosyada tutar:
//     <DataDir>\logs\manga_error_reports.log
// - Istege bagli olarak GitHub Issues API uzerinden veya onceden doldurulmus
//   GitHub Issue baglantisiyla bildirim gonderir.
//
#include <cstdint>
#include <string>
#include <vector>

namespace gm::diag {

struct RestTraceEntry {
    int64_t     epochMs = 0;
    std::string timeStr;          // HH:MM:SS.mmm
    int         durationMs = 0;
    bool        isEngineEvent = false;
    std::string transport;        // WinHTTP, WebView2-LaneC, Engine, Crawler...
    std::string method;           // GET, POST veya asama adi
    std::string url;              // sir/token parametreleri maskelenmis URL
    std::string finalUrl;
    std::string host;             // kucuk harf domain
    int         status = 0;
    std::string contentType;
    size_t      responseBytes = 0;
    bool        isBinaryPayload = false;
    std::string errorOrChallenge;
    std::string responsePreview;  // yalniz metin/JSON/HTML ozeti; ikili dosyada bos
};

struct IssueReportData {
    std::wstring mangaTitle;
    std::string  mirrorName;
    std::string  mangaUrl;
    std::wstring chapterTitle;
    std::string  chapterUrl;
    int          chapterIndex = -1;
    int          totalChapters = 0;
    int          loadedPages = 0;
    int          totalPages = 0;
    int          failedDecodePages = 0;
    int          currentPage = 0; // 1-tabanli
    bool         tabLoading = false;
    bool         tabFailed = false;
    std::wstring tabStatus;
    std::wstring category;        // orn. "Sayfalar Yüklenmiyor", "Eksik Sayfa Var"
    std::wstring userNote;        // kullanicinin girdigi serbest aciklama
};

struct GithubSubmitResult {
    bool        usedApi = false;
    bool        apiCreated = false;
    int         issueNumber = 0;
    std::string issueUrl;
    std::string prefillUrl;
    std::string markdownBody;
    std::string error;
};

class IssueReporter {
public:
    static IssueReporter& Instance();

    // Tekil yerel hata bildirim dosyasi (<DataDir>\logs\manga_error_reports.log)
    static std::wstring ReportLogPath();

    // HTTP / REST yanitini temizleyerek dairesel tani tamponuna kaydeder.
    // Resim/ikili dosya govdeleri otomatik ayiklanir, loga yalniz durum/boyut yazilir.
    void RecordHttpTrace(const std::string& method,
                         const std::string& url,
                         const std::string& finalUrl,
                         const std::string& transport,
                         int status,
                         const std::string& contentType,
                         const std::string& body,
                         const std::string& errorOrChallenge,
                         int durationMs);

    // Yuksek seviye motor / tarayici asama kaydi (orn. bolum resim listesi sayisi, crawler durumu).
    void RecordEngineEvent(const std::string& stage,
                           const std::string& url,
                           const std::string& detail);

    // Testler ve inceleme icin mevcut iz tamponunun kopyasi.
    std::vector<RestTraceEntry> GetRecentTraces() const;
    void ClearTraces();

    // Yapilandirilmis rapor metinleri uretir.
    std::string FormatLocalEntry(const IssueReportData& data, std::string* outReportId = nullptr) const;
    std::string FormatGithubTitle(const IssueReportData& data) const;
    std::string FormatGithubMarkdown(const IssueReportData& data, const std::string& reportId) const;

    // Tekil yerel manga_error_reports.log dosyasina atomik/thread-safe ekler.
    bool SaveToLocalLog(const IssueReportData& data,
                        std::string* outReportId = nullptr,
                        std::wstring* outPath = nullptr);

    // GitHub Issue olusturuldugunda yerel tekil log dosyasina referans satirini ekler.
    void AppendGithubLinkToLocalLog(const std::string& reportId, int issueNumber, const std::string& issueUrl);

    // Token varsa dogrudan GitHub REST API ile Issue acar; yoksa (veya yetki basarisizsa)
    // tarayicida acilabilecek onceden doldurulmus new-issue URL'sini ve Markdown metnini dondurur.
    GithubSubmitResult SubmitToGithub(const IssueReportData& data,
                                      const std::string& reportId,
                                      const std::wstring& repoSlug,
                                      const std::wstring& configuredToken);

    // Yardimci: govdenin ikili/resim/dosya olup olmadigini tespit eder (birim testlerine acik).
    static bool IsBinaryPayload(const std::string& contentType, const std::string& url, const std::string& body);
    static std::string SanitizeBodyPreview(const std::string& contentType, const std::string& body, size_t maxBytes = 420);
    static std::string RedactUrlSecrets(const std::string& url);
};

} // namespace gm::diag
