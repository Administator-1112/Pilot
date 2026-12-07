import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import {
  type ApAction,
  type UipcAction,
  backupModulesJson,
  downloadAndInstallModule,
  fetchCommunityCatalog,
  getPatchOverview,
  installModule,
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
import type {
  CameraDevice,
  CommunityCatalog,
  PatchOverview,
  PatchRunResult,
  PilotModuleItem,
  SdCardInfo,
} from "./types";

type PageId = "devices" | "modules" | "community" | "logs" | "ap_patch" | "uipc";
type CommunityTab = "official" | "community" | "ports";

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
    text: "就绪",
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
        setStatusMsg({ text: `已连接 ${pick.drive} (${pick.label})` });
      } else {
        setDrive("");
        setModules([]);
        setStatusMsg({ text: "未检测到可移动 SD 卡" });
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
  }, [inTauri, drive]);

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
      if (data.error) {
        setStatusMsg({ text: `社区索引部分回退本地缓存` });
      }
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
  useEffect(() => {
    activeDriveRef.current = activeSd?.drive ?? "";
  }, [activeSd]);
  useEffect(() => {
    pageRef.current = page;
  }, [page]);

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
          setStatusMsg({ err: true, text: "未检测到 SD 卡，无法导入模块" });
          return;
        }
        const soFiles = paths.filter((p) => p.toLowerCase().endsWith(".so"));
        if (soFiles.length === 0) {
          setStatusMsg({ err: true, text: "仅支持拖入 .so 模块文件" });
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
              ? soFiles[0].split(/[\\/]/).pop()
              : `${soFiles.length} 个模块`;
          setStatusMsg({ text: `已拖入并启用 ${label}` });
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
        setStatusMsg({ text: `已切换到 ${nextDrive}` });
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
      setStatusMsg({ text: `${!m.enabled ? "已启用" : "已禁用"} ${m.name}` });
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
      title: "删除模块",
      message: `确认从 ${targetDrive}\\pilot 删除 ${m.name} 吗？`,
      danger: true,
      onConfirm: async () => {
        setConfirmModal(null);
        setBusy(true);
        try {
          const updated = await removeModule(targetDrive, m.name);
          setModules(updated);
          setStatusMsg({ text: `已删除 ${m.name}` });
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
      setStatusMsg({ text: `已导入并启用 ${src.split(/[\\/]/).pop()}` });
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
      setStatusMsg({ text: `已备份: ${p}` });
    } catch (e) {
      setStatusMsg({ err: true, text: String(e) });
    }
  };

  const runApNow = async (action: ApAction) => {
    if (!inTauri || patchBusy) return;
    setPatchBusy(`ap:${action}`);
    setApLog("");
    setStatusMsg({ text: `正在执行 AP ${action}，请保持相机连接...` });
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
        title: "确认执行 AP 写入操作",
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
    setStatusMsg({ text: `正在执行 UIPC v4 ${action}，请保持相机连接...` });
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
        title: "确认执行 CP 固件写入",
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
    if (!st) return { cls: "muted", text: "未校验" };
    if (st === "patched") return { cls: "ok", text: "已安装" };
    if (st === "prepared" || st === "baseline") return { cls: "ok", text: "可写入" };
    if (st === "patched_pilot_mismatch") return { cls: "warn", text: "pilot.so 不一致" };
    if (st === "writer_ok") return { cls: "ok", text: "自检通过" };
    if (st === "unknown") return { cls: "danger", text: "不匹配" };
    if (st === "cleaned") return { cls: "muted", text: "已清理" };
    return { cls: "danger", text: "异常" };
  }, [apResult]);

  const uipcBadge = useMemo(() => {
    const st = uipcResult?.detectedState;
    if (!st) return { cls: "muted", text: "未校验" };
    if (st === "patched") return { cls: "ok", text: "已安装" };
    if (st === "baseline" || st === "mixed_safe") return { cls: "ok", text: "可写入" };
    if (st === "writer_ok") return { cls: "ok", text: "自检通过" };
    if (st === "danger") return { cls: "danger", text: "需修复" };
    if (st === "unknown") return { cls: "danger", text: "不匹配" };
    if (st === "cleaned") return { cls: "muted", text: "已清理" };
    return { cls: "danger", text: "异常" };
  }, [uipcResult]);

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
    setStatusMsg({ text: `正在下载并校验 ${label}...` });
    try {
      const updated = await downloadAndInstallModule(
        activeSd.drive,
        downloadUrl,
        sha256 ?? "",
        fileName
      );
      setModules(updated);
      setStatusMsg({ text: `已下载校验并安装 ${label} 到 ${activeSd.drive}\\pilot` });
    } catch (e) {
      setStatusMsg({ err: true, text: String(e) });
    } finally {
      setDownloadingId(null);
    }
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

        <div className="nav-group">常规</div>
        <button
          className={`nav-item ${page === "devices" ? "active" : ""}`}
          onClick={() => setPage("devices")}
        >
          <span>设备与存储卡</span>
          <span className="nav-pill">{sdCards.length}</span>
        </button>
        <button
          className={`nav-item ${page === "modules" ? "active" : ""}`}
          onClick={() => setPage("modules")}
        >
          <span>模块管理</span>
          <span className="nav-pill">
            {enabledCount}/{modules.length}
          </span>
        </button>
        <button
          className={`nav-item ${page === "community" ? "active" : ""}`}
          onClick={() => setPage("community")}
        >
          <span>模块社区</span>
        </button>
        <button
          className={`nav-item ${page === "logs" ? "active" : ""}`}
          onClick={() => setPage("logs")}
        >
          <span>日志查看</span>
        </button>

        <div className="nav-group">固件与底层</div>
        <button
          className={`nav-item ${page === "ap_patch" ? "active" : ""}`}
          onClick={() => setPage("ap_patch")}
        >
          <span>AP 补丁</span>
          {apResult && <span className="nav-pill">{apBadge.text}</span>}
        </button>
        <button
          className={`nav-item ${page === "uipc" ? "active" : ""}`}
          onClick={() => setPage("uipc")}
        >
          <span>UIPC v4</span>
          {uipcResult && <span className="nav-pill">{uipcBadge.text}</span>}
        </button>
      </aside>

      {/* Right content area */}
      <main className="main">
        {page === "devices" && (
          <>
            <header className="page-header">
              <div className="page-title">设备与存储卡</div>
              <div className="header-actions">
                <button className="btn" onClick={refreshAll} disabled={busy || !inTauri}>
                  {busy ? "刷新中..." : "重新扫描"}
                </button>
              </div>
            </header>
            <div className="page-body">
              <div className="group-box">
                <div className="group-head">
                  <span>USB Sony 相机（VID_054C）</span>
                  <span className="mono">{camLoading ? "检测中..." : `${cameras.length} 台`}</span>
                </div>
                {cameras.length === 0 ? (
                  <div className="info-row">
                    <div>
                      <div className="muted">未检测到 USB 连接的 Sony 相机</div>
                      <div className="info-sub">连接 USB 数据线并开启相机后点击「重新扫描」</div>
                    </div>
                    <span className="tag muted">离线</span>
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
                  <span>SD 存储卡（点击切换当前操作卡）</span>
                  <span className="mono">{sdCards.length} 张</span>
                </div>
                {sdCards.length === 0 ? (
                  <div className="info-row">
                    <div>
                      <div className="muted">未检测到可移动 SD 卡</div>
                      <div className="info-sub">插入读卡器或将相机设为大容量存储 (MSC)</div>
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
                          剩余 {fmtSize(sd.freeBytes)} / 共 {fmtSize(sd.totalBytes)} ·{" "}
                          {sd.hasPilot
                            ? `已启用 ${sd.enabledCount} / ${sd.totalSoCount} 个模块`
                            : "未发现 pilot/ 目录"}
                        </div>
                      </div>
                      <div style={{ display: "flex", alignItems: "center", gap: 8 }}>
                        <span className={`tag ${sd.hasPilot ? "ok" : "warn"}`}>
                          {sd.hasPilot ? "Pilot 就绪" : "未安装"}
                        </span>
                        <button
                          className="btn"
                          onClick={(e) => {
                            e.stopPropagation();
                            openInExplorer(`${sd.drive}\\pilot`);
                          }}
                        >
                          打开目录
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
                模块管理{" "}
                {activeSd && (
                  <span className="muted" style={{ fontWeight: 400, fontSize: 12 }}>
                    · {activeSd.drive}\pilot
                  </span>
                )}
              </div>
              <div className="header-actions">
                <button className="btn" onClick={refreshAll} disabled={busy || !inTauri}>
                  刷新
                </button>
                <button
                  className="btn"
                  disabled={!activeSd?.hasPilot || !inTauri}
                  onClick={onBackup}
                >
                  备份配置
                </button>
                <button
                  className="btn primary"
                  disabled={!activeSd || busy || !inTauri}
                  onClick={onInstall}
                >
                  导入 .so
                </button>
              </div>
            </header>
            <div className="page-body">
              {!activeSd ? (
                <div className="placeholder">
                  <h3>未检测到 SD 卡</h3>
                  <p>请插入装有 Pilot 的 SD 卡后点击右上角「刷新」。</p>
                </div>
              ) : modules.length === 0 ? (
                <div className="placeholder">
                  <h3>暂无模块</h3>
                  <p>当前存储卡未发现 .so 模块，可点击「导入 .so」添加。</p>
                </div>
              ) : (
                <div className="group-box">
                  <table>
                    <thead>
                      <tr>
                        <th style={{ width: 44 }}>启用</th>
                        <th>模块文件</th>
                        <th style={{ width: 68 }}>状态</th>
                        <th style={{ width: 72 }}>体积</th>
                        <th style={{ width: 92 }}>修改时间</th>
                        <th style={{ width: 108 }}>操作</th>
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
                              <span className="tag danger">缺失</span>
                            ) : !m.inConfig ? (
                              <span className="tag warn">未登记</span>
                            ) : m.enabled ? (
                              <span className="tag ok">已启用</span>
                            ) : (
                              <span className="tag muted">已关闭</span>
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
                              日志
                            </button>
                            <button
                              className="btn ghost danger"
                              disabled={busy}
                              onClick={() => onRemove(m)}
                            >
                              删除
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
              <div className="page-title">模块社区</div>
              <div className="header-actions">
                <button
                  className="btn"
                  disabled={commLoading || !inTauri}
                  onClick={loadCommunity}
                >
                  {commLoading ? "刷新中..." : "刷新"}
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
                    官方模块 ({catalog?.officialModules.length ?? 0})
                  </button>
                  <button
                    className={`seg-tab ${commTab === "community" ? "active" : ""}`}
                    onClick={() => setCommTab("community")}
                  >
                    社区模块 ({catalog?.communityModules.length ?? 0})
                  </button>
                  <button
                    className={`seg-tab ${commTab === "ports" ? "active" : ""}`}
                    onClick={() => setCommTab("ports")}
                  >
                    机身移植 ({catalog?.ports.length ?? 0})
                  </button>
                </div>
                <input
                  className="input"
                  style={{ flex: 1 }}
                  placeholder="搜索名称、作者、机型或描述..."
                  value={commQuery}
                  onChange={(e) => setCommQuery(e.target.value)}
                />
              </div>

              {commLoading && !catalog ? (
                <div className="placeholder">
                  <h3>正在加载模块索引...</h3>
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
                      return <div className="info-row muted">暂无匹配的官方模块</div>;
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
                      const zh = m.i18n?.["zh-CN"];
                      const displayName = zh?.name || m.name;
                      const displayDesc = zh?.description || m.description;
                      return (
                        <div className="comm-row" key={m.id}>
                          <div style={{ minWidth: 0 }}>
                            <div className="comm-title">
                              <strong>{displayName}</strong>
                              <span className="tag muted mono">v{m.version}</span>
                              {upToDate ? (
                                <span className="tag ok">已最新</span>
                              ) : installed ? (
                                <span className="tag warn">可更新</span>
                              ) : null}
                            </div>
                            <div className="comm-desc">{displayDesc}</div>
                            <div className="comm-meta mono">
                              <span>{m.modules.join(", ")}</span>
                              <span>机型: {m.devices.join(", ")}</span>
                              {m.requires.length > 0 && (
                                <span>依赖: {m.requires.join(", ")}</span>
                              )}
                            </div>
                          </div>
                          <div className="action-btns">
                            {m.releases && (
                              <button className="btn ghost" onClick={() => openUrl(m.releases)}>
                                发布页
                              </button>
                            )}
                            {m.downloadUrl && m.downloadUrl.toLowerCase().endsWith(".so") ? (
                              <button
                                className={upToDate ? "btn" : "btn primary"}
                                disabled={!activeSd || !!downloadingId || !inTauri || upToDate}
                                title={
                                  upToDate
                                    ? "卡内模块哈希与最新版本一致"
                                    : activeSd
                                      ? `下载并校验后安装到 ${activeSd.drive}\\pilot`
                                      : "请先插入 SD 卡"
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
                                  ? "安装中..."
                                  : upToDate
                                    ? "已是最新"
                                    : installed
                                      ? "更新"
                                      : "安装"}
                              </button>
                            ) : (
                              m.repo && (
                                <button className="btn" onClick={() => openUrl(m.repo)}>
                                  源码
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
                      return <div className="info-row muted">暂无匹配的社区模块</div>;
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
                              注意: {m.notes}
                            </div>
                          )}
                          <div className="comm-meta mono">
                            <span>机型: {m.models.join(", ")}</span>
                            <span>FW: {m.firmware.join(", ")}</span>
                            {m.requires.length > 0 && (
                              <span>依赖: {m.requires.join(", ")}</span>
                            )}
                          </div>
                        </div>
                        <div className="action-btns">
                          {m.repo && (
                            <button className="btn ghost" onClick={() => openUrl(m.repo)}>
                              仓库
                            </button>
                          )}
                          {m.downloadUrl && m.downloadUrl.toLowerCase().endsWith(".so") ? (
                            <button
                              className="btn"
                              disabled={!activeSd || !!downloadingId || !inTauri}
                              title={activeSd ? `下载并校验后安装到 ${activeSd.drive}\\pilot` : "请先插入 SD 卡"}
                              onClick={() =>
                                onDirectInstall(m.id, m.name, m.downloadUrl!, m.sha256)
                              }
                            >
                              {downloadingId === m.id ? "安装中..." : "安装"}
                            </button>
                          ) : (
                            m.releases && (
                              <button className="btn" onClick={() => openUrl(m.releases)}>
                                下载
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
                      return <div className="info-row muted">暂无匹配的机身移植</div>;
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
                              仓库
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
              <div className="page-title">日志查看</div>
              <div className="header-actions">
                <button
                  className="btn"
                  disabled={!activeSd}
                  onClick={() => activeSd && loadLog(activeSd.drive, logSource)}
                >
                  刷新日志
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
                  <option value="__main__">主日志 (pilot/log.txt)</option>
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
                  placeholder="按关键字过滤（例如 STILL_HUB / CP_HDR / MULTI_EXP）"
                  value={logFilter}
                  onChange={(e) => setLogFilter(e.target.value)}
                />
              </div>
              <pre className="log-pre">{filteredLog || "(无日志内容)"}</pre>
            </div>
          </>
        )}

        {page === "ap_patch" && (
          <>
            <header className="page-header">
              <div className="page-title">
                AP 补丁{" "}
                <span className={`tag ${apBadge.cls}`} style={{ marginLeft: 6 }}>
                  {apBadge.text}
                </span>
              </div>
              <div className="header-actions">
                <button
                  className="btn ghost"
                  onClick={() => setApAdvOpen((v) => !v)}
                >
                  {apAdvOpen ? "收起维护" : "维护选项"}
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
                    {patchInfo?.ap.ready ? "就绪" : "缺失"}
                  </span>
                </div>
                {patchInfo && patchInfo.ap.missingFiles.length > 0 && (
                  <div className="meta-strip" style={{ color: "var(--danger)" }}>
                    缺失: {patchInfo.ap.missingFiles.join(", ")}
                  </div>
                )}
                <div className="action-row">
                  <div className="action-btns">
                    <button
                      className="btn primary"
                      disabled={!patchInfo?.ap.ready || !!patchBusy || !inTauri}
                      onClick={() => execAp("prepare_ap")}
                    >
                      {patchBusy === "ap:prepare_ap" ? "校验中..." : "1. 校验"}
                    </button>
                    <button
                      className="btn danger-outline"
                      disabled={
                        !patchInfo?.ap.ready ||
                        !!patchBusy ||
                        !inTauri ||
                        !apResult?.canWrite
                      }
                      onClick={() =>
                        execAp(
                          "install",
                          "确认写入 AP 补丁与 /usr/lib/pilot.so？\n\n期间请勿断开 USB，完成后需拔电池重启。"
                        )
                      }
                    >
                      {patchBusy === "ap:install" ? "写入中..." : "2. 写入"}
                    </button>
                  </div>
                  <span className="muted" style={{ fontSize: 11.5 }}>
                    {patchBusy?.startsWith("ap:")
                      ? "执行中，请勿断开 USB"
                      : apResult?.canWrite
                        ? "校验通过"
                        : "请先校验"}
                  </span>
                </div>
                {apAdvOpen && (
                  <div className="adv-bar">
                    <span className="muted" style={{ fontSize: 11.5 }}>维护</span>
                    <div className="action-btns">
                      <button
                        className="btn"
                        disabled={!patchInfo?.ap.ready || !!patchBusy || !inTauri}
                        onClick={() => execAp("check")}
                      >
                        校验哈希
                      </button>
                      <button
                        className="btn"
                        disabled={!patchInfo?.ap.ready || !!patchBusy || !inTauri}
                        onClick={() => execAp("writer_check")}
                      >
                        写入器自检
                      </button>
                      <button
                        className="btn"
                        disabled={!patchInfo?.ap.ready || !!patchBusy || !inTauri}
                        onClick={() =>
                          execAp(
                            "update_pilot",
                            "确认更新 /usr/lib/pilot.so？完成后需拔电池重启。"
                          )
                        }
                      >
                        更新 pilot.so
                      </button>
                      <button
                        className="btn danger-outline"
                        disabled={!patchInfo?.ap.ready || !!patchBusy || !inTauri}
                        onClick={() =>
                          execAp(
                            "restore",
                            "确认卸载 AP 启动补丁（仅还原 4 个补丁窗口）？完成后需拔电池重启。"
                          )
                        }
                      >
                        卸载补丁
                      </button>
                      <button
                        className="btn"
                        disabled={!patchInfo?.ap.ready || !!patchBusy || !inTauri}
                        onClick={() => execAp("clean")}
                      >
                        清理暂存
                      </button>
                    </div>
                  </div>
                )}
              </div>

              <div className="group-box" style={{ flex: 1, minHeight: 0, display: "flex", flexDirection: "column" }}>
                <div className="group-head">
                  <span>执行日志</span>
                  <button className="btn ghost" onClick={() => setApLog("")} disabled={!apLog}>
                    清空
                  </button>
                </div>
                <pre
                  ref={apLogRef}
                  className="log-pre patch-log"
                  style={{ border: "none", borderRadius: 0 }}
                >
                  {apLog || "暂无输出"}
                </pre>
              </div>
            </div>
          </>
        )}

        {page === "uipc" && (
          <>
            <header className="page-header">
              <div className="page-title">
                UIPC v4{" "}
                <span className={`tag ${uipcBadge.cls}`} style={{ marginLeft: 6 }}>
                  {uipcBadge.text}
                </span>
              </div>
              <div className="header-actions">
                <button
                  className="btn ghost"
                  onClick={() => setUipcAdvOpen((v) => !v)}
                >
                  {uipcAdvOpen ? "收起维护" : "维护选项"}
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
                    {patchInfo?.uipc.ready ? "就绪" : "缺失"}
                  </span>
                </div>
                {patchInfo && patchInfo.uipc.missingFiles.length > 0 && (
                  <div className="meta-strip" style={{ color: "var(--danger)" }}>
                    缺失: {patchInfo.uipc.missingFiles.join(", ")}
                  </div>
                )}
                <div className="action-row">
                  <div className="action-btns">
                    <button
                      className="btn primary"
                      disabled={!patchInfo?.uipc.ready || !!patchBusy || !inTauri}
                      onClick={() => execUipc("cp_check")}
                    >
                      {patchBusy === "uipc:cp_check" ? "校验中..." : "1. 校验"}
                    </button>
                    <button
                      className="btn danger-outline"
                      disabled={
                        !patchInfo?.uipc.ready ||
                        !!patchBusy ||
                        !inTauri ||
                        !uipcResult?.canWrite
                      }
                      onClick={() =>
                        execUipc(
                          "cp_install",
                          "确认向 /cp/cpapp-b.bin 写入 UIPC v4 补丁？\n\n期间切勿断电、拔线或操作相机，完成后需拔电池冷启动。"
                        )
                      }
                    >
                      {patchBusy === "uipc:cp_install" ? "写入中..." : "2. 写入"}
                    </button>
                  </div>
                  <span className="muted" style={{ fontSize: 11.5 }}>
                    {patchBusy?.startsWith("uipc:")
                      ? "执行中，请勿断开 USB"
                      : uipcResult?.canWrite
                        ? "校验通过"
                        : "请先校验"}
                  </span>
                </div>
                {uipcAdvOpen && (
                  <div className="adv-bar">
                    <span className="muted" style={{ fontSize: 11.5 }}>维护</span>
                    <div className="action-btns">
                      <button
                        className="btn"
                        disabled={!patchInfo?.uipc.ready || !!patchBusy || !inTauri}
                        onClick={() => execUipc("cp_writer_check")}
                      >
                        写入器自检
                      </button>
                      <button
                        className="btn danger-outline"
                        disabled={!patchInfo?.uipc.ready || !!patchBusy || !inTauri}
                        onClick={() =>
                          execUipc(
                            "cp_restore",
                            "确认卸载 UIPC v4 补丁（仅还原 UIPC v4 的 2 个补丁窗口）？完成后需拔电池冷启动。"
                          )
                        }
                      >
                        卸载补丁
                      </button>
                      <button
                        className="btn danger-outline"
                        disabled={!patchInfo?.uipc.ready || !!patchBusy || !inTauri}
                        onClick={() =>
                          execUipc(
                            "cp_repair_restore",
                            "仅在 UIPC v4 写入中断导致异常时使用，强制回写 UIPC v4 窗口原值。确认继续？"
                          )
                        }
                      >
                        中断修复
                      </button>
                      <button
                        className="btn"
                        disabled={!patchInfo?.uipc.ready || !!patchBusy || !inTauri}
                        onClick={() => execUipc("cp_clean")}
                      >
                        清理暂存
                      </button>
                    </div>
                  </div>
                )}
              </div>

              <div className="group-box" style={{ flex: 1, minHeight: 0, display: "flex", flexDirection: "column" }}>
                <div className="group-head">
                  <span>执行日志</span>
                  <button
                    className="btn ghost"
                    onClick={() => setUipcLog("")}
                    disabled={!uipcLog}
                  >
                    清空
                  </button>
                </div>
                <pre
                  ref={uipcLogRef}
                  className="log-pre patch-log"
                  style={{ border: "none", borderRadius: 0 }}
                >
                  {uipcLog || "暂无输出"}
                </pre>
              </div>
            </div>
          </>
        )}

        <footer className="statusbar">
          <span className={statusMsg.err ? "err" : ""}>{statusMsg.text}</span>
          <span className="mono">
            {activeSd ? `${activeSd.drive}\\pilot` : "未连接 SD 卡"}
          </span>
        </footer>
      </main>

      {dragHover && activeSd && (
        <div className="drop-overlay">
          松开以导入 .so 模块到 {activeSd.drive}\pilot
        </div>
      )}

      {confirmModal && (
        <div className="modal-mask" onClick={() => setConfirmModal(null)}>
          <div className="modal-card" onClick={(e) => e.stopPropagation()}>
            <div className="modal-head">{confirmModal.title}</div>
            <div className="modal-body">{confirmModal.message}</div>
            <div className="modal-foot">
              <button className="btn" onClick={() => setConfirmModal(null)}>
                取消
              </button>
              <button
                className={confirmModal.danger ? "btn danger-outline" : "btn primary"}
                onClick={confirmModal.onConfirm}
              >
                确认执行
              </button>
            </div>
          </div>
        </div>
      )}
    </div>
  );
}
