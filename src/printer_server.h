#pragma once

#include "app_constants.h"
#include "config.h"
#include "driver_probe.h"
#include "render_engine.h"
#include "scanner.h"

#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>

struct PrinterDetails {
    std::wstring printerName;
    std::wstring driverName;
    std::wstring printerPortName;
};

struct WebPrinterEntry {
    int index = 0;
    std::wstring printerName;
    std::wstring driverName;
    std::wstring hostName;
    std::wstring hostIp;
    std::wstring tcpPortName;
    int port = 9100;
    std::wstring addrMode = L"auto"; // "auto", "ip" or "name": how the client port targets the server
    std::wstring driverArchiveName;
    std::wstring driverArchivePath;
    bool captClass = false;       // CAPT-class vendor driver: clients must use an inbox class driver
};

// One accepted RAW connection, heap allocated so the SEH-guarded handler
// only receives trivially-copyable arguments (MSVC C2712 forbids __try in
// functions whose frames require object unwinding).
struct RawClientJob {
    SOCKET clientSocket = INVALID_SOCKET;
    // sockaddr_storage: the server now listens on both IPv4 and IPv6, so an
    // accepted peer may be either family.
    sockaddr_storage clientAddress{};
    PrinterConfigEntry printer;
};

class PrinterServer {
public:
    explicit PrinterServer(std::function<void(const std::wstring&)> logCallback = nullptr);
    ~PrinterServer();

    // RAII helpers defined in the .cpp; touch the job counters and the
    // in-flight payload byte budget.
    friend class ScopedServerJob;
    friend class ScopedJobBytes;

    AppConfig GetConfigCopy() const;
    void UpdateConfig(const AppConfig& config);
    bool SaveConfig();
    std::wstring GetConfigPath() const;

    bool Start();
    void Stop();
    bool IsRunning() const;
    std::wstring GetWebUrl() const;
    std::wstring GetLogDirectory() const;

    std::vector<std::wstring> EnumerateInstalledPrinters() const;
    PrinterDetails QueryPrinterDetails(const std::wstring& printerName) const;

    bool TestConnection(const std::wstring& host, int port, const std::string* payload, std::wstring* resultLog);

    bool AddToStartup(std::wstring* message) const;
    bool RemoveFromStartup(std::wstring* message) const;
    bool IsStartupEnabled(std::wstring* commandLine) const;

private:
    struct ListenerContext {
        SOCKET socketHandle = INVALID_SOCKET;
        PrinterConfigEntry printer;
        std::thread thread;
    };

    struct DriverManifestInfo {
        std::wstring driverName;
        std::wstring infPath;
        std::wstring archiveName;
        std::wstring sourceFolder;
        std::vector<std::wstring> files;
    };

    void Log(const std::wstring& message) const;
    // Log verbosity only shapes the on-screen list; AppendPersistentLogLine
    // always records every line, so the file log stays complete for
    // diagnosis no matter which UI level is selected.
    // Essential outcomes/errors are shown at every level; Log() messages are
    // hidden when the UI level is "concise"; LogVerbose() developer traces
    // are shown only at "verbose".
    void LogEssential(const std::wstring& message) const;
    void LogVerbose(const std::wstring& message) const;
    int UiLogOrder() const;
    std::wstring UiText(const std::wstring& english, const std::wstring& traditionalChinese) const;
    // In-flight worker accounting. Detached job threads touch members, the
    // log sink and the GDI stack, so Stop() must drain them before the
    // destructor tears down state and WSACleanup runs (the intermittent
    // 0xC0000005 on shutdown was exactly this race). The same counter is the
    // concurrency cap: accept loops acquire a slot (bounded by
    // kMaxConcurrentJobs) before spawning a worker, so a flood of clients
    // cannot exhaust threads or memory.
    bool AcquireJobSlot();
    void JobLeave();
    void WaitForActiveJobs();
    // Archives: enforce a total-size quota on %TEMP%\PrtEasyServer_jobs so
    // years of diagnostic dumps cannot fill the disk.
    void CleanupJobArchiveQuota() const;
    std::vector<PrinterConfigEntry> GetActivePrinters() const;
    int GetWebPort() const;
    std::vector<WebPrinterEntry> BuildWebEntries() const;
    std::wstring BuildInstallerBatchContent(const WebPrinterEntry& entry) const;
    // Multi-printer installer: one BAT that installs every selected queue in
    // sequence, expecting the merged batch ZIP (pkg_<n>/ sub folders) next to
    // itself. Entries keep their own driver/port/devmode/addrMode settings.
    std::wstring BuildBatchInstallerBatchContent(const std::vector<WebPrinterEntry>& entries) const;
    // Merged driver archive for the batch installer: pkg_<n>/ sub folder per
    // selected (non-CAPT) printer inside a single PrtEasyServer-Batch.zip.
    bool BuildBatchDriverArchive(const std::vector<WebPrinterEntry>& entries,
                                 const std::wstring& zipPath,
                                 std::wstring* errorText);
    std::string RenderWebPage() const;
    std::string RenderScanPage() const;
    std::string RenderScanResultsPage() const;

    void RawAcceptLoop(ListenerContext* listener);
    // SEH-guarded entries. Access violations are structured exceptions that
    // C++ try/catch cannot intercept under /EHsc; the wrappers convert them
    // into log entries so one bad job can never kill the whole server.
    // MSVC forbids __try in functions that require object unwinding (C2712),
    // so the guarded wrappers only take trivially-copyable arguments: the
    // per-connection job is heap allocated and freed inside the wrapper.
    void HandleRawClientGuarded(RawClientJob* job);
    // MSVC-only SEH frame. Must not construct any object with a destructor
    // (C2712): the inner call therefore takes const references.
    void HandleRawClientSehRun(RawClientJob* job);
    void HandleRawClientInner(SOCKET clientSocket, const sockaddr_storage& clientAddress,
                              const PrinterConfigEntry& printer);
    bool PrintRaw(const std::vector<unsigned char>& data, const std::wstring& printerName, const std::wstring& mode) const;
    // WritePrinter succeeding only means the local spooler accepted the RAW
    // bytes; the job still has to leave the queue through the port monitor.
    // Watch the submitted job briefly and log whether it printed or got
    // parked (offline / paused / paper out / blocked), so a silent no-output
    // printer is visible in the log instead of a misleading "sent N bytes".
    void WatchRawJobStatus(const std::wstring& printerName, DWORD jobId, DWORD bytes) const;
    bool PrintRendered(const std::vector<unsigned char>& data,
                       const std::wstring& printerName,
                       const RenderJobOptions& options,
                       std::wstring* errorText) const;

    // For AUTO mode: resolves the configured "auto" placeholder into a concrete
    // transport (raw / xps / render) using the job content and the cached
    // driver profile for the target printer.
    std::wstring ResolveEffectiveMode(const std::wstring& printerName, const std::vector<unsigned char>& data) const;

    void HttpAcceptLoop(SOCKET listenSocket);
    void HandleHttpClient(SOCKET clientSocket);
    void HandleHttpClientGuarded(SOCKET clientSocket);
    // SEH frame separated from HandleHttpClientGuarded (C2712: the job
    // counter guard needs unwinding, __try forbids it in the same function).
    void HandleHttpClientSehRun(SOCKET clientSocket);
    void HandleHttpClientInner(SOCKET clientSocket);
    // Logs a structured-exception crash from the SEH wrappers without
    // creating C++ objects inside the __except block itself.
    static void ReportSehCrash(PrinterServer* server, const wchar_t* where, unsigned int code);
    void SendHttpResponse(SOCKET clientSocket,
                          int statusCode,
                          const std::string& statusText,
                          const std::string& contentType,
                          const std::string& body,
                          const std::vector<std::pair<std::string, std::string>>& extraHeaders = {}) const;
    void SendHttpFile(SOCKET clientSocket,
                      const std::wstring& path,
                      const std::string& contentType,
                      const std::string& downloadName) const;

    bool QueryDriverManifest(const WebPrinterEntry& entry, DriverManifestInfo* info, std::wstring* errorText) const;
    bool EnsureDriverArchive(const WebPrinterEntry& entry, std::wstring* archivePath, std::wstring* errorText);
    bool CreateDriverArchiveFromManifest(const DriverManifestInfo& info, const std::wstring& archivePath,
                                         const std::vector<unsigned char>& devmodeBlob,
                                         const std::vector<unsigned char>& formsBlob,
                                         const std::vector<unsigned char>& driverDataBlob,
                                         std::wstring* errorText) const;
    bool CreateDriverArchiveFromFolder(const std::wstring& sourceFolder, const std::wstring& archivePath,
                                       const std::vector<unsigned char>& devmodeBlob,
                                       const std::vector<unsigned char>& formsBlob,
                                       const std::vector<unsigned char>& driverDataBlob,
                                       std::wstring* errorText) const;
    std::wstring GetDriverArchiveDirectory() const;
    std::wstring GetDriverArchivePath(const std::wstring& driverName) const;
    void StartDriverPackagingThread();
    void DriverPackagingWorker();

    bool EnsureFirewallPortRule(int port, const std::wstring& ruleName) const;
    void EnsureFirewallRules() const;

    ConfigStore configStore_;
    mutable std::mutex configMutex_;
    // Serialises driver-archive creation (slow, up to ~80 s) so concurrent
    // web downloads do not race. Print jobs must NOT take this lock; they
    // only read driverProfiles_ under driverProfilesMutex_ below.
    mutable std::mutex driverMutex_;
    // Guards the per-printer driver capability profiles. Only ever held for
    // a short map lookup/insert so AUTO-mode job routing never blocks on
    // packaging or probing work.
    mutable std::mutex driverProfilesMutex_;
    // Per-printer driver capability profiles, populated in Start() so AUTO mode
    // can resolve a concrete transport at job time without probing per request.
    std::map<std::wstring, DriverProfile> driverProfiles_;
    std::function<void(const std::wstring&)> logCallback_;
    AppConfig config_;
    // Snapshot of config_.logLevel as a small ordering (0 concise, 1 normal,
    // 2 verbose) so Log()/LogVerbose() can gate the UI callback without
    // taking configMutex_ (Log is called from many locks' critical sections).
    std::atomic<int> uiLogOrder_{0};
    std::vector<std::unique_ptr<ListenerContext>> listeners_;
    SOCKET httpSocket_ = INVALID_SOCKET;
    std::thread httpThread_;
    // Opportunistic IPv6 listener for the web page / print API (mirrors the
    // RAW dual-stack listeners). :: with IPV6_V6ONLY so it never conflicts
    // with the IPv4 socket above; machines without IPv6 simply skip it.
    SOCKET httpSocketV6_ = INVALID_SOCKET;
    std::thread httpThreadV6_;
    std::thread driverThread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stopRequested_{false};
    // Number of detached worker threads currently executing a job; joined by
    // WaitForActiveJobs() during Stop() and capped by AcquireJobSlot().
    std::mutex jobCountMutex_;
    std::condition_variable jobCountCv_;
    int activeJobs_ = 0;
    // Resident payload bytes of all in-flight jobs (RAW payloads + HTTP
    // bodies). Capped so a LAN flood cannot exhaust memory.
    std::atomic<long long> inFlightJobBytes_{0};
};
