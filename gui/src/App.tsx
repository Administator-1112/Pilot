import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import {
  type ApAction,
  type UipcAction,
  backupModulesJson,
  checkServiceDriver,
  downloadAndInstallModule,
  fetchCommunityCatalog,
  getPatchOverview,
  installModule,
  installWinusbDriver,
  isTauriRuntime,
  listSdModules,
  onFileDrop,
  onPatchLog,
  openExternalUrl,
  openInExplorer,
  pickSoFile,
  readLogTail,
  removeModule,
  runApAction,
  runUipcAction,
  scanCameras,
  scanSdCards,
  toggleModule,
} from "./api";
import { type Lang, MESSAGES, loadInitialLang } from "./i18n";
import type {
  CameraDevice,
  CommunityCatalog,
  PatchOverview,
  PatchRunResult,
  PilotModuleItem,
  SdCardInfo,
  ServiceDriverStatus,
} from "./types";

type PageId =
  | "devices"
  | "modules"
  | "community"
  | "logs"
  | "ap_patch"
  | "uipc"
  | "settings";
type CommunityTab = "official" | "community" | "ports";

const APP_VERSION = "0.1.0";
const PILOT_REPO_URL = "https://github.com/Himpq/Pilot";

const BUILD_STACK = [
  { name: "Tauri v2", desc: "Desktop application shell & WebView2 runtime", url: "https://tauri.app" },
  { name: "React 19 + TypeScript + Vite", desc: "Frontend user interface", url: "https://react.dev" },
  { name: "Rust", desc: "Native Win32 disk/USB scanning, SHA-256 & process bridge", url: "https://www.rust-lang.org" },
  { name: "Python 3.13 Embeddable", desc: "Portable runtime for official Pilot flash toolchain", url: "https://www.python.org" },
  { name: "Sony-PMCA-RE + pyusb + libusb", desc: "USB MSC / service mode authentication & Jiritsu transport", url: "https://github.com/ma1co/Sony-PMCA-RE" },
  { name: "libwdi", desc: "Built-in Windows WinUSB driver installer (LGPL)", url: "https://github.com/pbatard/libwdi" },
];

function fmtSize(bytes: number): string {
  if (bytes <= 0) return "0 B";
  const u = ["B", "KB", "MB", "GB"];
  let i = 0;
  let v = bytes;
  while (v >= 1024 && i < u.length - 1) {
    v /= 1024;
    i++;
  }
  return `${v.toFixed(i >= 2 ? 1 : 0)} ${u[i]}`;
}

export function App() {
  const inTauri = isTauriRuntime();
  const [lang, setLang] = useState<Lang>(loadInitialLang);
  const t = MESSAGES[lang];

  const changeLang = (next: Lang) => {
    setLang(next);
    try {
      localStorage.setItem("pilot-gui-lang", next);
    } catch {
      // ignore
    }
  };

  const [page, setPage] = useState<PageId>("modules");
  const [sdCards, setSdCards] = useState<SdCardInfo[]>([]);
  const [cameras, setCameras] = useState<CameraDevice[]>([]);
  const [camLoading, setCamLoading] = useState(false);
  const [drive, setDrive] = useState<string>("");
  const [modules, setModules] = useState<PilotModuleItem[]>([]);
  const [logSource, setLogSource] = useState("__main__");
  const [logFilter, setLogFilter] = useState("");
  const [logText, setLogText] = useState("");
  const [busy, setBusy] = useState(false);
  const [statusMsg, setStatusMsg] = useState<{ err?: boolean; text: string }>({
    text: MESSAGES[loadInitialLang()].ready,
  });

  // Patcher state
  const [patchInfo, setPatchInfo] = useState<PatchOverview | null>(null);
  const [patchBusy, setPatchBusy] = useState<string | null>(null);
  const [apResult, setApResult] = useState<PatchRunResult | null>(null);
  const [uipcResult, setUipcResult] = useState<PatchRunResult | null>(null);
  const [apLog, setApLog] = useState<string>("");
  const [uipcLog, setUipcLog] = useState<string>("");
  const [apAdvOpen, setApAdvOpen] = useState(false);
  const [uipcAdvOpen, setUipcAdvOpen] = useState(false);
  const [confirmModal, setConfirmModal] = useState<{
    title: string;
    message: string;
    danger?: boolean;
    onConfirm: () => void;
  } | null>(null);
  const apLogRef = useRef<HTMLPreElement | null>(null);
  const uipcLogRef = useRef<HTMLPreElement | null>(null);

  // Community catalog state
  const [catalog, setCatalog] = useState<CommunityCatalog | null>(null);
  const [commLoading, setCommLoading] = useState(false);
  const [commTab, setCommTab] = useState<CommunityTab>("official");
  const [commQuery, setCommQuery] = useState("");
  const [downloadingId, setDownloadingId] = useState<string | null>(null);
  const [dragHover, setDragHover] = useState(false);
  const [driverStatus, setDriverStatus] = useState<ServiceDriverStatus | null>(null);
  const [driverBusy, setDriverBusy] = useState(false);

  const activeSd = useMemo(
    () => sdCards.find((s) => s.drive === drive) ?? sdCards[0],
    [sdCards, drive]
  );

  const refreshAll = useCallback(async () => {
    if (!inTauri) return;
    setBusy(true);
    try {
      const cards = await scanSdCards();
      setSdCards(cards);
      if (cards.length > 0) {
        const pick =
          cards.find((c) => c.drive === drive) ??
          cards.find((c) => c.hasPilot) ??
          cards[0];
        setDrive(pick.drive);
        if (pick.hasPilot) {
          setModules(await listSdModules(pick.drive));
        } else {
          setModules([]);
        }
        setStatusMsg({ text: t.connectedDrive(pick.drive, pick.label) });
      } else {
        setDrive("");
        setModules([]);
        setStatusMsg({ text: t.noSdCard });
      }
    } catch (e) {
      setStatusMsg({ err: true, text: String(e) });
    } finally {
      setBusy(false);
    }

    setCamLoading(true);
    scanCameras()
      .then((cams) => setCameras(cams))
      .catch(() => setCameras([]))
      .finally(() => setCamLoading(false));

    checkServiceDriver()
      .then((st) => setDriverStatus(st))
      .catch(() => setDriverStatus(null));
  }, [inTauri, drive, t]);

  const loadPatchOverview = useCallback(async () => {
    if (!inTauri) return;
    try {
      setPatchInfo(await getPatchOverview());
    } catch (e) {
      setStatusMsg({ err: true, text: String(e) });
    }
  }, [inTauri]);

  const loadCommunity = useCallback(async () => {
    if (!inTauri) return;
    setCommLoading(true);
    try {
      const data = await fetchCommunityCatalog();
      setCatalog(data);
    } catch (e) {
      setStatusMsg({ err: true, text: String(e) });
    } finally {
      setCommLoading(false);
    }
  }, [inTauri]);

  useEffect(() => {
    if (page === "community" && !catalog && !commLoading) {
      void loadCommunity();
    }
  }, [page, catalog, commLoading, loadCommunity]);

  const activeDriveRef = useRef<string>("");
  const pageRef = useRef<PageId>(page);
  const tRef = useRef(t);
  useEffect(() => {
    activeDriveRef.current = activeSd?.drive ?? "";
  }, [activeSd]);
  useEffect(() => {
    pageRef.current = page;
  }, [page]);
  useEffect(() => {
    tRef.current = t;
  }, [t]);

  useEffect(() => {
    if (!inTauri) return;
    let alive = true;
    let unlisten: (() => void) | null = null;
    onFileDrop({
      onEnter: () => {
        if (alive && pageRef.current === "modules" && activeDriveRef.current) {
          setDragHover(true);
        }
      },
      onLeave: () => {
        if (alive) setDragHover(false);
      },
      onDrop: async (paths) => {
        if (!alive) return;
        setDragHover(false);
        if (pageRef.current !== "modules") return;
        const targetDrive = activeDriveRef.current;
        if (!targetDrive) {
          setStatusMsg({ err: true, text: tRef.current.dropNoSd });
          return;
        }
        const soFiles = paths.filter((p) => p.toLowerCase().endsWith(".so"));
        if (soFiles.length === 0) {
          setStatusMsg({ err: true, text: tRef.current.dropOnlySo });
          return;
        }
        setBusy(true);
        try {
          let updated: PilotModuleItem[] = [];
          for (const f of soFiles) {
            updated = await installModule(targetDrive, f, true);
          }
          setModules(updated);
          const label =
            soFiles.length === 1
              ? soFiles[0].split(/[\\/]/).pop() ?? ""
              : tRef.current.droppedCount(soFiles.length);
          setStatusMsg({ text: tRef.current.droppedMod(label) });
        } catch (e) {
          setStatusMsg({ err: true, text: String(e) });
        } finally {
          setBusy(false);
        }
      },
    }).then((fn) => {
      if (alive) unlisten = fn;
      else fn();
    });
    return () => {
      alive = false;
      if (unlisten) unlisten();
    };
  }, [inTauri]);

  useEffect(() => {
    refreshAll();
    loadPatchOverview();
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, []);

  useEffect(() => {
    if (!inTauri) return;
    let active = true;
    let unlisten: (() => void) | null = null;
    onPatchLog((ev) => {
      if (!active) return;
      if (ev.target === "ap_patch") {
        setApLog((prev) => (prev ? `${prev}\n${ev.line}` : ev.line));
      } else if (ev.target === "uipc") {
        setUipcLog((prev) => (prev ? `${prev}\n${ev.line}` : ev.line));
      }
    }).then((fn) => {
      if (active) unlisten = fn;
      else fn();
    });
    return () => {
      active = false;
      if (unlisten) unlisten();
    };
  }, [inTauri]);

  useEffect(() => {
    if (apLogRef.current) {
      apLogRef.current.scrollTop = apLogRef.current.scrollHeight;
    }
  }, [apLog]);

  useEffect(() => {
    if (uipcLogRef.current) {
      uipcLogRef.current.scrollTop = uipcLogRef.current.scrollHeight;
    }
  }, [uipcLog]);

  const selectDrive = async (nextDrive: string) => {
    setDrive(nextDrive);
    const card = sdCards.find((c) => c.drive === nextDrive);
    if (card?.hasPilot) {
      try {
        setModules(await listSdModules(nextDrive));
        setStatusMsg({ text: t.switchedDrive(nextDrive) });
      } catch (e) {
        setModules([]);
        setStatusMsg({ err: true, text: String(e) });
      }
    } else {
      setModules([]);
    }
  };

  const loadLog = useCallback(
    async (d: string, src: string) => {
      if (!inTauri || !d) return;
      try {
        setLogText(await readLogTail(d, src === "__main__" ? null : src, 250));
      } catch (e) {
        setLogText(String(e));
      }
    },
    [inTauri]
  );

  useEffect(() => {
    if (page === "logs" && activeSd?.hasPilot) {
      loadLog(activeSd.drive, logSource);
    }
  }, [page, activeSd, logSource, loadLog]);

  const onToggle = async (m: PilotModuleItem) => {
    if (!activeSd) return;
    setBusy(true);
    try {
      const updated = await toggleModule(activeSd.drive, m.name, !m.enabled);
      setModules(updated);
      setStatusMsg({
        text: !m.enabled ? t.toggledOn(m.name) : t.toggledOff(m.name),
      });
    } catch (e) {
      setStatusMsg({ err: true, text: String(e) });
    } finally {
      setBusy(false);
    }
  };

  const onRemove = (m: PilotModuleItem) => {
    if (!activeSd || busy) return;
    const targetDrive = activeSd.drive;
    setConfirmModal({
      title: t.deleteTitle,
      message: t.deleteConfirm(targetDrive, m.name),
      danger: true,
      onConfirm: async () => {
        setConfirmModal(null);
        setBusy(true);
        try {
          const updated = await removeModule(targetDrive, m.name);
          setModules(updated);
          setStatusMsg({ text: t.deletedMod(m.name) });
        } catch (e) {
          setStatusMsg({ err: true, text: String(e) });
        } finally {
          setBusy(false);
        }
      },
    });
  };

  const onInstall = async () => {
    if (!activeSd) return;
    try {
      const src = await pickSoFile();
      if (!src) return;
      setBusy(true);
      const updated = await installModule(activeSd.drive, src, true);
      setModules(updated);
      setStatusMsg({ text: t.importedMod(src.split(/[\\/]/).pop() ?? src) });
    } catch (e) {
      setStatusMsg({ err: true, text: String(e) });
    } finally {
      setBusy(false);
    }
  };

  const onBackup = async () => {
    if (!activeSd) return;
    try {
      const p = await backupModulesJson(activeSd.drive);
      setStatusMsg({ text: t.backedUp(p) });
    } catch (e) {
      setStatusMsg({ err: true, text: String(e) });
    }
  };

  const runApNow = async (action: ApAction) => {
    if (!inTauri || patchBusy) return;
    setPatchBusy(`ap:${action}`);
    setApLog("");
    setStatusMsg({ text: t.runningAp(action) });
    try {
      const res = await runApAction(action);
      setApResult(res);
      setStatusMsg({ err: !res.ok, text: res.summary });
      if (action === "prepare_ap") {
        void loadPatchOverview();
      }
    } catch (e) {
      setStatusMsg({ err: true, text: String(e) });
      setApLog((prev) => (prev ? `${prev}\nERROR: ${String(e)}` : `ERROR: ${String(e)}`));
    } finally {
      setPatchBusy(null);
    }
  };

  const execAp = (action: ApAction, confirmText?: string) => {
    if (!inTauri || patchBusy) return;
    if (confirmText) {
      setConfirmModal({
        title: t.confirmApTitle,
        message: confirmText,
        danger: true,
        onConfirm: () => {
          setConfirmModal(null);
          void runApNow(action);
        },
      });
      return;
    }
    void runApNow(action);
  };

  const runUipcNow = async (action: UipcAction) => {
    if (!inTauri || patchBusy) return;
    setPatchBusy(`uipc:${action}`);
    setUipcLog("");
    setStatusMsg({ text: t.runningCp(action) });
    try {
      const res = await runUipcAction(action);
      setUipcResult(res);
      setStatusMsg({ err: !res.ok, text: res.summary });
    } catch (e) {
      setStatusMsg({ err: true, text: String(e) });
      setUipcLog((prev) => (prev ? `${prev}\nERROR: ${String(e)}` : `ERROR: ${String(e)}`));
    } finally {
      setPatchBusy(null);
    }
  };

  const execUipc = (action: UipcAction, confirmText?: string) => {
    if (!inTauri || patchBusy) return;
    if (confirmText) {
      setConfirmModal({
        title: t.confirmCpTitle,
        message: confirmText,
        danger: true,
        onConfirm: () => {
          setConfirmModal(null);
          void runUipcNow(action);
        },
      });
      return;
    }
    void runUipcNow(action);
  };

  const apBadge = useMemo(() => {
    const st = apResult?.detectedState;
    if (!st) return { cls: "muted", text: t.bUnchecked };
    if (st === "patched") return { cls: "ok", text: t.bInstalled };
    if (st === "prepared" || st === "baseline") return { cls: "ok", text: t.bWritable };
    if (st === "patched_pilot_mismatch") return { cls: "warn", text: t.bPilotMismatch };
    if (st === "writer_ok") return { cls: "ok", text: t.bSelfTestOk };
    if (st === "unknown") return { cls: "danger", text: t.bMismatch };
    if (st === "cleaned") return { cls: "muted", text: t.bCleaned };
    return { cls: "danger", text: t.bError };
  }, [apResult, t]);

  const uipcBadge = useMemo(() => {
    const st = uipcResult?.detectedState;
    if (!st) return { cls: "muted", text: t.bUnchecked };
    if (st === "patched") return { cls: "ok", text: t.bInstalled };
    if (st === "baseline" || st === "mixed_safe") return { cls: "ok", text: t.bWritable };
    if (st === "writer_ok") return { cls: "ok", text: t.bSelfTestOk };
    if (st === "danger") return { cls: "danger", text: t.bNeedRepair };
    if (st === "unknown") return { cls: "danger", text: t.bMismatch };
    if (st === "cleaned") return { cls: "muted", text: t.bCleaned };
    return { cls: "danger", text: t.bError };
  }, [uipcResult, t]);

  const filteredLog = useMemo(() => {
    if (!logFilter.trim()) return logText;
    const kw = logFilter.trim().toLowerCase();
    return logText
      .split("\n")
      .filter((l) => l.toLowerCase().includes(kw))
      .join("\n");
  }, [logText, logFilter]);

  const enabledCount = modules.filter((m) => m.enabled).length;
  const installedShaMap = useMemo(() => {
    const map = new Map<string, string>();
    for (const m of modules) {
      if (m.onDisk) {
        map.set(m.name, (m.sha256 || "").toLowerCase());
      }
    }
    return map;
  }, [modules]);

  const openUrl = (url: string) => {
    if (!url) return;
    openExternalUrl(url).catch((e) => setStatusMsg({ err: true, text: String(e) }));
  };

  const onDirectInstall = async (
    id: string,
    label: string,
    downloadUrl: string,
    sha256?: string,
    fileName?: string
  ) => {
    if (!activeSd || downloadingId) return;
    setDownloadingId(id);
    setStatusMsg({ text: t.downloadingMsg(label) });
    try {
      const updated = await downloadAndInstallModule(
        activeSd.drive,
        downloadUrl,
        sha256 ?? "",
        fileName
      );
      setModules(updated);
      setStatusMsg({ text: t.installedMsg(label, activeSd.drive) });
    } catch (e) {
      setStatusMsg({ err: true, text: String(e) });
    } finally {
      setDownloadingId(null);
    }
  };

  const onInstallWinusb = () => {
    if (!inTauri || driverBusy) return;
    setConfirmModal({
      title: t.driverConfirmTitle,
      message: t.driverConfirmMsg,
      onConfirm: async () => {
        setConfirmModal(null);
        setDriverBusy(true);
        setStatusMsg({ text: t.driverInstalling });
        try {
          const st = await installWinusbDriver();
          setDriverStatus(st);
          setStatusMsg({ text: t.driverInstallDone });
        } catch (e) {
          setStatusMsg({ err: true, text: String(e) });
        } finally {
          setDriverBusy(false);
        }
      },
    });
  };

  return (
    <div className="shell">
      {/* Left navigation */}
      <aside className="nav">
        <div className="nav-brand">
          <span>
            <em>Pilot</em> Manager
          </span>
        </div>

        <div className="nav-group">{t.navGeneral}</div>
        <button
          className={`nav-item ${page === "devices" ? "active" : ""}`}
          onClick={() => setPage("devices")}
        >
          <span>{t.navDevices}</span>
          <span className="nav-pill">{sdCards.length}</span>
        </button>
        <button
          className={`nav-item ${page === "modules" ? "active" : ""}`}
          onClick={() => setPage("modules")}
        >
          <span>{t.navModules}</span>
          <span className="nav-pill">
            {enabledCount}/{modules.length}
          </span>
        </button>
        <button
          className={`nav-item ${page === "community" ? "active" : ""}`}
          onClick={() => setPage("community")}
        >
          <span>{t.navCommunity}</span>
        </button>
        <button
          className={`nav-item ${page === "logs" ? "active" : ""}`}
          onClick={() => setPage("logs")}
        >
          <span>{t.navLogs}</span>
        </button>

        <div className="nav-group">{t.navFirmware}</div>
        <button
          className={`nav-item ${page === "ap_patch" ? "active" : ""}`}
          onClick={() => setPage("ap_patch")}
        >
          <span>{t.navAp}</span>
          {apResult && <span className="nav-pill">{apBadge.text}</span>}
        </button>
        <button
          className={`nav-item ${page === "uipc" ? "active" : ""}`}
          onClick={() => setPage("uipc")}
        >
          <span>{t.navUipc}</span>
          {uipcResult && <span className="nav-pill">{uipcBadge.text}</span>}
        </button>

        <div className="nav-bottom">
          <button
            className={`nav-item ${page === "settings" ? "active" : ""}`}
            onClick={() => setPage("settings")}
          >
            <span>{t.navSettings}</span>
            <span className="nav-pill">v{APP_VERSION}</span>
          </button>
        </div>
      </aside>

      {/* Right content area */}
      <main className="main">
        {page === "devices" && (
          <>
            <header className="page-header">
              <div className="page-title">{t.navDevices}</div>
              <div className="header-actions">
                <button className="btn" onClick={refreshAll} disabled={busy || !inTauri}>
                  {busy ? t.refreshing : t.rescan}
                </button>
              </div>
            </header>
            <div className="page-body">
              <div className="group-box">
                <div className="group-head">
                  <span>{t.usbSonyCameras}</span>
                  <span className="mono">
                    {camLoading ? t.detecting : t.unitCount(cameras.length)}
                  </span>
                </div>
                {cameras.length === 0 ? (
                  <div className="info-row">
                    <div>
                      <div className="muted">{t.noUsbCamera}</div>
                      <div className="info-sub">{t.noUsbCameraHint}</div>
                    </div>
                    <span className="tag muted">{t.offline}</span>
                  </div>
                ) : (
                  cameras.map((cam) => (
                    <div className="info-row" key={cam.pnpId}>
                      <div>
                        <div>{cam.name}</div>
                        <div className="info-sub mono">{cam.pnpId}</div>
                      </div>
                      <span className="tag ok">{cam.modeHint}</span>
                    </div>
                  ))
                )}
              </div>

              <div className="group-box">
                <div className="group-head">
                  <span>{t.driverGroup}</span>
                  <span
                    className={`tag ${
                      driverStatus?.status === "ok"
                        ? "ok"
                        : driverStatus?.status === "conflict"
                          ? "danger"
                          : "warn"
                    }`}
                  >
                    {driverStatus?.status === "ok"
                      ? t.driverOk(driverStatus.service)
                      : driverStatus?.status === "conflict"
                        ? t.driverConflict
                        : t.driverMissing}
                  </span>
                </div>
                <div className="info-row">
                  <div>
                    <div className="mono">USB\VID_054C&amp;PID_0336</div>
                    <div className="info-sub">
                      {driverStatus?.detail || "-"}
                    </div>
                  </div>
                  <button
                    className={driverStatus?.status === "ok" ? "btn" : "btn primary"}
                    disabled={!driverStatus?.helperAvailable || driverBusy || !inTauri}
                    onClick={onInstallWinusb}
                  >
                    {driverBusy
                      ? t.driverInstalling
                      : driverStatus?.status === "ok"
                        ? t.driverReinstallBtn
                        : t.driverInstallBtn}
                  </button>
                </div>
              </div>

              <div className="group-box">
                <div className="group-head">
                  <span>{t.sdCardsTitle}</span>
                  <span className="mono">{t.cardCount(sdCards.length)}</span>
                </div>
                {sdCards.length === 0 ? (
                  <div className="info-row">
                    <div>
                      <div className="muted">{t.noSdCard}</div>
                      <div className="info-sub">{t.noSdHint}</div>
                    </div>
                  </div>
                ) : (
                  sdCards.map((sd) => (
                    <div
                      key={sd.drive}
                      className={`info-row selectable ${activeSd?.drive === sd.drive ? "selected" : ""}`}
                      onClick={() => selectDrive(sd.drive)}
                    >
                      <div>
                        <div>
                          <strong>{sd.drive}</strong> {sd.label}{" "}
                          <span className="tag muted" style={{ marginLeft: 4 }}>
                            {sd.fileSystem}
                          </span>
                        </div>
                        <div className="info-sub mono">
                          {t.spaceSummary(fmtSize(sd.freeBytes), fmtSize(sd.totalBytes))} ·{" "}
                          {sd.hasPilot
                            ? t.enabledSummary(sd.enabledCount, sd.totalSoCount)
                            : t.noPilotDir}
                        </div>
                      </div>
                      <div style={{ display: "flex", alignItems: "center", gap: 8 }}>
                        <span className={`tag ${sd.hasPilot ? "ok" : "warn"}`}>
                          {sd.hasPilot ? t.pilotReady : t.notInstalled}
                        </span>
                        <button
                          className="btn"
                          onClick={(e) => {
                            e.stopPropagation();
                            openInExplorer(`${sd.drive}\\pilot`);
                          }}
                        >
                          {t.openDir}
                        </button>
                      </div>
                    </div>
                  ))
                )}
              </div>
            </div>
          </>
        )}

        {page === "modules" && (
          <>
            <header className="page-header">
              <div className="page-title">
                {t.navModules}{" "}
                {activeSd && (
                  <span className="muted" style={{ fontWeight: 400, fontSize: 12 }}>
                    · {activeSd.drive}\pilot
                  </span>
                )}
              </div>
              <div className="header-actions">
                <button className="btn" onClick={refreshAll} disabled={busy || !inTauri}>
                  {t.refresh}
                </button>
                <button
                  className="btn"
                  disabled={!activeSd?.hasPilot || !inTauri}
                  onClick={onBackup}
                >
                  {t.backupConfig}
                </button>
                <button
                  className="btn primary"
                  disabled={!activeSd || busy || !inTauri}
                  onClick={onInstall}
                >
                  {t.importSo}
                </button>
              </div>
            </header>
            <div className="page-body">
              {!activeSd ? (
                <div className="placeholder">
                  <h3>{t.noSdTitle}</h3>
                  <p>{t.noSdDesc}</p>
                </div>
              ) : modules.length === 0 ? (
                <div className="placeholder">
                  <h3>{t.noModulesTitle}</h3>
                  <p>{t.noModulesDesc}</p>
                </div>
              ) : (
                <div className="group-box">
                  <table>
                    <thead>
                      <tr>
                        <th style={{ width: 44 }}>{t.colEnable}</th>
                        <th>{t.colFile}</th>
                        <th style={{ width: 72 }}>{t.colStatus}</th>
                        <th style={{ width: 72 }}>{t.colSize}</th>
                        <th style={{ width: 92 }}>{t.colModified}</th>
                        <th style={{ width: 112 }}>{t.colActions}</th>
                      </tr>
                    </thead>
                    <tbody>
                      {modules.map((m) => (
                        <tr key={m.name}>
                          <td>
                            <input
                              type="checkbox"
                              checked={m.enabled}
                              disabled={busy || !m.onDisk}
                              onChange={() => onToggle(m)}
                            />
                          </td>
                          <td className="mono" title={m.name}>
                            {m.name}
                          </td>
                          <td>
                            {!m.onDisk ? (
                              <span className="tag danger">{t.tagMissing}</span>
                            ) : !m.inConfig ? (
                              <span className="tag warn">{t.tagUnregistered}</span>
                            ) : m.enabled ? (
                              <span className="tag ok">{t.tagEnabled}</span>
                            ) : (
                              <span className="tag muted">{t.tagDisabled}</span>
                            )}
                          </td>
                          <td className="mono muted">
                            {m.onDisk ? fmtSize(m.sizeBytes) : "-"}
                          </td>
                          <td className="mono muted">{m.modifiedAt || "-"}</td>
                          <td style={{ overflow: "visible", textOverflow: "clip" }}>
                            <button
                              className="btn ghost"
                              disabled={!m.hasModuleLog}
                              onClick={() => {
                                setLogSource(m.name);
                                setPage("logs");
                              }}
                            >
                              {t.btnLog}
                            </button>
                            <button
                              className="btn ghost danger"
                              disabled={busy}
                              onClick={() => onRemove(m)}
                            >
                              {t.btnDelete}
                            </button>
                          </td>
                        </tr>
                      ))}
                    </tbody>
                  </table>
                </div>
              )}
            </div>
          </>
        )}

        {page === "community" && (
          <>
            <header className="page-header">
              <div className="page-title">{t.navCommunity}</div>
              <div className="header-actions">
                <button
                  className="btn"
                  disabled={commLoading || !inTauri}
                  onClick={loadCommunity}
                >
                  {commLoading ? t.refreshing : t.refresh}
                </button>
              </div>
            </header>
            <div className="page-body">
              <div className="log-controls" style={{ alignItems: "center" }}>
                <div className="seg-tabs">
                  <button
                    className={`seg-tab ${commTab === "official" ? "active" : ""}`}
                    onClick={() => setCommTab("official")}
                  >
                    {t.tabOfficial(catalog?.officialModules.length ?? 0)}
                  </button>
                  <button
                    className={`seg-tab ${commTab === "community" ? "active" : ""}`}
                    onClick={() => setCommTab("community")}
                  >
                    {t.tabCommunity(catalog?.communityModules.length ?? 0)}
                  </button>
                  <button
                    className={`seg-tab ${commTab === "ports" ? "active" : ""}`}
                    onClick={() => setCommTab("ports")}
                  >
                    {t.tabPorts(catalog?.ports.length ?? 0)}
                  </button>
                </div>
                <input
                  className="input"
                  style={{ flex: 1 }}
                  placeholder={t.searchPlaceholder}
                  value={commQuery}
                  onChange={(e) => setCommQuery(e.target.value)}
                />
              </div>

              {commLoading && !catalog ? (
                <div className="placeholder">
                  <h3>{t.loadingIndex}</h3>
                </div>
              ) : (
                <div className="group-box">
                  {commTab === "official" && (() => {
                    const q = commQuery.trim().toLowerCase();
                    const list = (catalog?.officialModules ?? []).filter((m) => {
                      const zh = m.i18n?.["zh-CN"];
                      const hay = [
                        m.name,
                        m.id,
                        m.description,
                        zh?.name ?? "",
                        zh?.description ?? "",
                        ...m.modules,
                      ]
                        .join(" ")
                        .toLowerCase();
                      return !q || hay.includes(q);
                    });
                    if (list.length === 0) {
                      return <div className="info-row muted">{t.noOfficialMatch}</div>;
                    }
                    return list.map((m) => {
                      const localSha = m.modules
                        .map((so) => installedShaMap.get(so))
                        .find((v) => v !== undefined);
                      const installed = localSha !== undefined;
                      const upToDate =
                        installed &&
                        !!m.sha256 &&
                        localSha === m.sha256.toLowerCase();
                      const loc = lang === "zh-CN" ? m.i18n?.["zh-CN"] : undefined;
                      const displayName = loc?.name || m.name;
                      const displayDesc = loc?.description || m.description;
                      return (
                        <div className="comm-row" key={m.id}>
                          <div style={{ minWidth: 0 }}>
                            <div className="comm-title">
                              <strong>{displayName}</strong>
                              <span className="tag muted mono">v{m.version}</span>
                              {upToDate ? (
                                <span className="tag ok">{t.tagUpToDate}</span>
                              ) : installed ? (
                                <span className="tag warn">{t.tagUpdateAvail}</span>
                              ) : null}
                            </div>
                            <div className="comm-desc">{displayDesc}</div>
                            <div className="comm-meta mono">
                              <span>{m.modules.join(", ")}</span>
                              <span>
                                {t.labelModel}: {m.devices.join(", ")}
                              </span>
                              {m.requires.length > 0 && (
                                <span>
                                  {t.labelDeps}: {m.requires.join(", ")}
                                </span>
                              )}
                            </div>
                          </div>
                          <div className="action-btns">
                            {m.releases && (
                              <button className="btn ghost" onClick={() => openUrl(m.releases)}>
                                {t.btnReleasePage}
                              </button>
                            )}
                            {m.downloadUrl && m.downloadUrl.toLowerCase().endsWith(".so") ? (
                              <button
                                className={upToDate ? "btn" : "btn primary"}
                                disabled={!activeSd || !!downloadingId || !inTauri || upToDate}
                                title={
                                  upToDate
                                    ? t.tipUpToDate
                                    : activeSd
                                      ? t.tipInstallTo(activeSd.drive)
                                      : t.tipInsertSd
                                }
                                onClick={() =>
                                  onDirectInstall(
                                    m.id,
                                    displayName,
                                    m.downloadUrl!,
                                    m.sha256,
                                    m.modules[0]
                                  )
                                }
                              >
                                {downloadingId === m.id
                                  ? t.btnInstalling
                                  : upToDate
                                    ? t.btnUpToDate
                                    : installed
                                      ? t.btnUpdate
                                      : t.btnInstall}
                              </button>
                            ) : (
                              m.repo && (
                                <button className="btn" onClick={() => openUrl(m.repo)}>
                                  {t.btnSource}
                                </button>
                              )
                            )}
                          </div>
                        </div>
                      );
                    });
                  })()}

                  {commTab === "community" && (() => {
                    const q = commQuery.trim().toLowerCase();
                    const list = (catalog?.communityModules ?? []).filter(
                      (m) =>
                        !q ||
                        m.name.toLowerCase().includes(q) ||
                        m.author.toLowerCase().includes(q) ||
                        m.description.toLowerCase().includes(q) ||
                        m.models.some((x) => x.toLowerCase().includes(q))
                    );
                    if (list.length === 0) {
                      return <div className="info-row muted">{t.noCommunityMatch}</div>;
                    }
                    return list.map((m) => (
                      <div className="comm-row" key={m.id}>
                        <div style={{ minWidth: 0 }}>
                          <div className="comm-title">
                            <strong>{m.name}</strong>
                            <span className="tag muted">@{m.author}</span>
                            {m.status && <span className="tag warn">{m.status}</span>}
                          </div>
                          <div className="comm-desc">{m.description}</div>
                          {m.notes && (
                            <div className="comm-desc" style={{ color: "var(--warn)" }}>
                              {t.labelNote}: {m.notes}
                            </div>
                          )}
                          <div className="comm-meta mono">
                            <span>
                              {t.labelModel}: {m.models.join(", ")}
                            </span>
                            <span>FW: {m.firmware.join(", ")}</span>
                            {m.requires.length > 0 && (
                              <span>
                                {t.labelDeps}: {m.requires.join(", ")}
                              </span>
                            )}
                          </div>
                        </div>
                        <div className="action-btns">
                          {m.repo && (
                            <button className="btn ghost" onClick={() => openUrl(m.repo)}>
                              {t.btnRepo}
                            </button>
                          )}
                          {m.downloadUrl && m.downloadUrl.toLowerCase().endsWith(".so") ? (
                            <button
                              className="btn"
                              disabled={!activeSd || !!downloadingId || !inTauri}
                              title={activeSd ? t.tipInstallTo(activeSd.drive) : t.tipInsertSd}
                              onClick={() =>
                                onDirectInstall(m.id, m.name, m.downloadUrl!, m.sha256)
                              }
                            >
                              {downloadingId === m.id ? t.btnInstalling : t.btnInstall}
                            </button>
                          ) : (
                            m.releases && (
                              <button className="btn" onClick={() => openUrl(m.releases)}>
                                {t.btnDownload}
                              </button>
                            )
                          )}
                        </div>
                      </div>
                    ));
                  })()}

                  {commTab === "ports" && (() => {
                    const q = commQuery.trim().toLowerCase();
                    const list = (catalog?.ports ?? []).filter(
                      (p) =>
                        !q ||
                        p.name.toLowerCase().includes(q) ||
                        p.camera.toLowerCase().includes(q) ||
                        p.author.toLowerCase().includes(q) ||
                        p.description.toLowerCase().includes(q)
                    );
                    if (list.length === 0) {
                      return <div className="info-row muted">{t.noPortsMatch}</div>;
                    }
                    return list.map((p) => (
                      <div className="comm-row" key={p.id}>
                        <div style={{ minWidth: 0 }}>
                          <div className="comm-title">
                            <strong>{p.name}</strong>
                            <span className="tag muted">@{p.author}</span>
                            {p.status && <span className="tag warn">{p.status}</span>}
                          </div>
                          <div className="comm-desc">{p.description}</div>
                          <div className="comm-meta mono">
                            <span>{p.camera}</span>
                            <span>FW: {p.firmware.join(", ")}</span>
                            {p.cpUipc && <span>UIPC: {p.cpUipc}</span>}
                          </div>
                        </div>
                        <div className="action-btns">
                          {p.repo && (
                            <button className="btn" onClick={() => openUrl(p.repo)}>
                              {t.btnRepo}
                            </button>
                          )}
                        </div>
                      </div>
                    ));
                  })()}
                </div>
              )}
            </div>
          </>
        )}

        {page === "logs" && (
          <>
            <header className="page-header">
              <div className="page-title">{t.navLogs}</div>
              <div className="header-actions">
                <button
                  className="btn"
                  disabled={!activeSd}
                  onClick={() => activeSd && loadLog(activeSd.drive, logSource)}
                >
                  {t.refreshLog}
                </button>
              </div>
            </header>
            <div className="page-body">
              <div className="log-controls">
                <select
                  className="select"
                  value={logSource}
                  onChange={(e) => setLogSource(e.target.value)}
                >
                  <option value="__main__">{t.mainLog}</option>
                  {modules
                    .filter((m) => m.hasModuleLog)
                    .map((m) => (
                      <option key={m.name} value={m.name}>
                        {m.name} ({fmtSize(m.moduleLogBytes)})
                      </option>
                    ))}
                </select>
                <input
                  className="input"
                  style={{ flex: 1 }}
                  placeholder={t.logFilterPlaceholder}
                  value={logFilter}
                  onChange={(e) => setLogFilter(e.target.value)}
                />
              </div>
              <pre className="log-pre">{filteredLog || t.noLogContent}</pre>
            </div>
          </>
        )}

        {page === "ap_patch" && (
          <>
            <header className="page-header">
              <div className="page-title">
                {t.navAp}{" "}
                <span className={`tag ${apBadge.cls}`} style={{ marginLeft: 6 }}>
                  {apBadge.text}
                </span>
              </div>
              <div className="header-actions">
                <button
                  className="btn ghost"
                  onClick={() => setApAdvOpen((v) => !v)}
                >
                  {apAdvOpen ? t.maintClose : t.maintOpen}
                </button>
              </div>
            </header>
            <div className="page-body">
              <div className="group-box">
                <div className="meta-strip">
                  <span>
                    {patchInfo?.ap.model ?? "ILCE-6700"} · FW {patchInfo?.ap.firmware ?? "2.00"} · /usr/lib/appFw.so
                  </span>
                  <span className={`tag ${patchInfo?.ap.ready ? "ok" : "danger"}`}>
                    {patchInfo?.ap.ready ? t.statusReady : t.statusMissing}
                  </span>
                </div>
                {patchInfo && patchInfo.ap.missingFiles.length > 0 && (
                  <div className="meta-strip" style={{ color: "var(--danger)" }}>
                    {t.missingPrefix}: {patchInfo.ap.missingFiles.join(", ")}
                  </div>
                )}
                <div className="action-row">
                  <div className="action-btns">
                    <button
                      className="btn primary"
                      disabled={!patchInfo?.ap.ready || !!patchBusy || !inTauri}
                      onClick={() => execAp("prepare_ap")}
                    >
                      {patchBusy === "ap:prepare_ap" ? t.stepVerifying : t.stepVerify}
                    </button>
                    <button
                      className="btn danger-outline"
                      disabled={
                        !patchInfo?.ap.ready ||
                        !!patchBusy ||
                        !inTauri ||
                        !apResult?.canWrite
                      }
                      onClick={() => execAp("install", t.confirmApInstall)}
                    >
                      {patchBusy === "ap:install" ? t.stepWriting : t.stepWrite}
                    </button>
                  </div>
                  <span className="muted" style={{ fontSize: 11.5 }}>
                    {patchBusy?.startsWith("ap:")
                      ? t.hintRunning
                      : apResult?.canWrite
                        ? t.hintVerified
                        : t.hintVerifyFirst}
                  </span>
                </div>
                {apAdvOpen && (
                  <div className="adv-bar">
                    <span className="muted" style={{ fontSize: 11.5 }}>
                      {t.maintLabel}
                    </span>
                    <div className="action-btns">
                      <button
                        className="btn"
                        disabled={!patchInfo?.ap.ready || !!patchBusy || !inTauri}
                        onClick={() => execAp("check")}
                      >
                        {t.btnCheckHash}
                      </button>
                      <button
                        className="btn"
                        disabled={!patchInfo?.ap.ready || !!patchBusy || !inTauri}
                        onClick={() => execAp("writer_check")}
                      >
                        {t.btnWriterCheck}
                      </button>
                      <button
                        className="btn"
                        disabled={!patchInfo?.ap.ready || !!patchBusy || !inTauri}
                        onClick={() => execAp("update_pilot", t.confirmApUpdatePilot)}
                      >
                        {t.btnUpdatePilot}
                      </button>
                      <button
                        className="btn danger-outline"
                        disabled={!patchInfo?.ap.ready || !!patchBusy || !inTauri}
                        onClick={() => execAp("restore", t.confirmApRestore)}
                      >
                        {t.btnUninstallPatch}
                      </button>
                      <button
                        className="btn"
                        disabled={!patchInfo?.ap.ready || !!patchBusy || !inTauri}
                        onClick={() => execAp("clean")}
                      >
                        {t.btnClean}
                      </button>
                    </div>
                  </div>
                )}
              </div>

              <div className="group-box" style={{ flex: 1, minHeight: 0, display: "flex", flexDirection: "column" }}>
                <div className="group-head">
                  <span>{t.execLog}</span>
                  <button className="btn ghost" onClick={() => setApLog("")} disabled={!apLog}>
                    {t.clear}
                  </button>
                </div>
                <pre
                  ref={apLogRef}
                  className="log-pre patch-log"
                  style={{ border: "none", borderRadius: 0 }}
                >
                  {apLog || t.noOutput}
                </pre>
              </div>
            </div>
          </>
        )}

        {page === "uipc" && (
          <>
            <header className="page-header">
              <div className="page-title">
                {t.navUipc}{" "}
                <span className={`tag ${uipcBadge.cls}`} style={{ marginLeft: 6 }}>
                  {uipcBadge.text}
                </span>
              </div>
              <div className="header-actions">
                <button
                  className="btn ghost"
                  onClick={() => setUipcAdvOpen((v) => !v)}
                >
                  {uipcAdvOpen ? t.maintClose : t.maintOpen}
                </button>
              </div>
            </header>
            <div className="page-body">
              <div className="group-box">
                <div className="meta-strip">
                  <span>
                    {patchInfo?.ap.model ?? "ILCE-6700"} · FW {patchInfo?.ap.firmware ?? "2.00"} · /cp/cpapp-b.bin
                  </span>
                  <span className={`tag ${patchInfo?.uipc.ready ? "ok" : "danger"}`}>
                    {patchInfo?.uipc.ready ? t.statusReady : t.statusMissing}
                  </span>
                </div>
                {patchInfo && patchInfo.uipc.missingFiles.length > 0 && (
                  <div className="meta-strip" style={{ color: "var(--danger)" }}>
                    {t.missingPrefix}: {patchInfo.uipc.missingFiles.join(", ")}
                  </div>
                )}
                <div className="action-row">
                  <div className="action-btns">
                    <button
                      className="btn primary"
                      disabled={!patchInfo?.uipc.ready || !!patchBusy || !inTauri}
                      onClick={() => execUipc("cp_check")}
                    >
                      {patchBusy === "uipc:cp_check" ? t.stepVerifying : t.stepVerify}
                    </button>
                    <button
                      className="btn danger-outline"
                      disabled={
                        !patchInfo?.uipc.ready ||
                        !!patchBusy ||
                        !inTauri ||
                        !uipcResult?.canWrite
                      }
                      onClick={() => execUipc("cp_install", t.confirmCpInstall)}
                    >
                      {patchBusy === "uipc:cp_install" ? t.stepWriting : t.stepWrite}
                    </button>
                  </div>
                  <span className="muted" style={{ fontSize: 11.5 }}>
                    {patchBusy?.startsWith("uipc:")
                      ? t.hintRunning
                      : uipcResult?.canWrite
                        ? t.hintVerified
                        : t.hintVerifyFirst}
                  </span>
                </div>
                {uipcAdvOpen && (
                  <div className="adv-bar">
                    <span className="muted" style={{ fontSize: 11.5 }}>
                      {t.maintLabel}
                    </span>
                    <div className="action-btns">
                      <button
                        className="btn"
                        disabled={!patchInfo?.uipc.ready || !!patchBusy || !inTauri}
                        onClick={() => execUipc("cp_writer_check")}
                      >
                        {t.btnWriterCheck}
                      </button>
                      <button
                        className="btn danger-outline"
                        disabled={!patchInfo?.uipc.ready || !!patchBusy || !inTauri}
                        onClick={() => execUipc("cp_restore", t.confirmCpRestore)}
                      >
                        {t.btnUninstallPatch}
                      </button>
                      <button
                        className="btn danger-outline"
                        disabled={!patchInfo?.uipc.ready || !!patchBusy || !inTauri}
                        onClick={() => execUipc("cp_repair_restore", t.confirmCpRepair)}
                      >
                        {t.btnRepair}
                      </button>
                      <button
                        className="btn"
                        disabled={!patchInfo?.uipc.ready || !!patchBusy || !inTauri}
                        onClick={() => execUipc("cp_clean")}
                      >
                        {t.btnClean}
                      </button>
                    </div>
                  </div>
                )}
              </div>

              <div className="group-box" style={{ flex: 1, minHeight: 0, display: "flex", flexDirection: "column" }}>
                <div className="group-head">
                  <span>{t.execLog}</span>
                  <button
                    className="btn ghost"
                    onClick={() => setUipcLog("")}
                    disabled={!uipcLog}
                  >
                    {t.clear}
                  </button>
                </div>
                <pre
                  ref={uipcLogRef}
                  className="log-pre patch-log"
                  style={{ border: "none", borderRadius: 0 }}
                >
                  {uipcLog || t.noOutput}
                </pre>
              </div>
            </div>
          </>
        )}

        {page === "settings" && (
          <>
            <header className="page-header">
              <div className="page-title">{t.settingsTitle}</div>
            </header>
            <div className="page-body">
              <div className="group-box">
                <div className="group-head">
                  <span>{t.langGroup}</span>
                </div>
                <div className="info-row">
                  <div>
                    <div>{t.langLabel}</div>
                    <div className="info-sub">{t.langDesc}</div>
                  </div>
                  <div className="seg-tabs">
                    <button
                      className={`seg-tab ${lang === "zh-CN" ? "active" : ""}`}
                      onClick={() => changeLang("zh-CN")}
                    >
                      简体中文
                    </button>
                    <button
                      className={`seg-tab ${lang === "en" ? "active" : ""}`}
                      onClick={() => changeLang("en")}
                    >
                      English
                    </button>
                  </div>
                </div>
              </div>

              <div className="group-box">
                <div className="group-head">
                  <span>{t.aboutGroup}</span>
                  <span className="mono">v{APP_VERSION}</span>
                </div>
                <div className="info-row">
                  <div>{t.appVersionLabel}</div>
                  <div className="mono muted">Pilot Manager v{APP_VERSION}</div>
                </div>
                <div className="info-row">
                  <div>{t.licenseLabel}</div>
                  <div className="mono muted">GPL-3.0</div>
                </div>
                <div className="info-row">
                  <div>{t.repoLabel}</div>
                  <button className="btn ghost" onClick={() => openUrl(PILOT_REPO_URL)}>
                    {t.openGithub}
                  </button>
                </div>
              </div>

              <div className="group-box">
                <div className="group-head">
                  <span>{t.buildGroup}</span>
                </div>
                <div className="meta-strip">{t.buildIntro}</div>
                {BUILD_STACK.map((item) => (
                  <div className="info-row" key={item.name}>
                    <div>
                      <div>{item.name}</div>
                      <div className="info-sub">{item.desc}</div>
                    </div>
                    <button className="btn ghost" onClick={() => openUrl(item.url)}>
                      Link
                    </button>
                  </div>
                ))}
              </div>
            </div>
          </>
        )}

        <footer className="statusbar">
          <span className={statusMsg.err ? "err" : ""}>{statusMsg.text}</span>
          <span className="mono">
            {activeSd ? `${activeSd.drive}\\pilot` : t.noSdShort}
          </span>
        </footer>
      </main>

      {dragHover && activeSd && (
        <div className="drop-overlay">{t.dropOverlay(activeSd.drive)}</div>
      )}

      {confirmModal && (
        <div className="modal-mask" onClick={() => setConfirmModal(null)}>
          <div className="modal-card" onClick={(e) => e.stopPropagation()}>
            <div className="modal-head">{confirmModal.title}</div>
            <div className="modal-body">{confirmModal.message}</div>
            <div className="modal-foot">
              <button className="btn" onClick={() => setConfirmModal(null)}>
                {t.cancel}
              </button>
              <button
                className={confirmModal.danger ? "btn danger-outline" : "btn primary"}
                onClick={confirmModal.onConfirm}
              >
                {t.confirmExec}
              </button>
            </div>
          </div>
        </div>
      )}
    </div>
  );
}
