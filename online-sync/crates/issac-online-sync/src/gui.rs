use std::collections::HashMap;
use std::ffi::c_void;
use std::time::Duration;

use gpui::{
    App, AppContext as _, Bounds, Context, Div, FocusHandle, FontWeight, KeyBinding, KeyDownEvent,
    Rgba, SharedString, Stateful, SystemNotification, SystemNotificationAction,
    SystemNotificationResponse, Task, Window, WindowBounds, WindowOptions, actions, div,
    prelude::*, px, rgb, size,
};
use gpui_platform::application;
use issac_online_sync_core::{IpcEventRecord, IpcLayout, IpcSnapshot, PayloadKind, ProcessKey};
use raw_window_handle::{HasWindowHandle, RawWindowHandle};
use windows::Win32::Foundation::HWND;

use crate::online_mod::{self, EnableOutcome, PatchState};
use crate::supervisor::{ModelSnapshot, Supervisor, TargetView};
use crate::{log_export, win32};

const TITLE: &str = concat!("IssacOnlineSync ", env!("CARGO_PKG_VERSION"));
const NOTIFICATION_PREFIX: &str = "issac-online-sync-injected-";
const WINDOW_WIDTH: f32 = 960.0;
const WINDOW_HEIGHT: f32 = 720.0;
const SIDEBAR_WIDTH: f32 = 250.0;

const BASALT: u32 = 0x0C1217;
const PANEL: u32 = 0x151E25;
const RAISED: u32 = 0x1C2932;
const INK: u32 = 0xE7EFF2;
const MUTED: u32 = 0x8BA0A9;
const SIGNAL: u32 = 0xD69E4B;
const DANGER: u32 = 0xE06C62;
const SUCCESS: u32 = 0x69B58C;
const DISPLAY_FONT: &str = "Bahnschrift SemiCondensed";
const BODY_FONT: &str = "Segoe UI";
const MONO_FONT: &str = "Cascadia Mono";

actions!(dashboard, [FocusNext, FocusPrevious]);

struct Dashboard {
    supervisor: Supervisor,
    snapshot: ModelSnapshot,
    selected: Option<ProcessKey>,
    showing_exited: Option<ProcessKey>,
    last_known: HashMap<ProcessKey, TargetView>,
    target_focus: HashMap<ProcessKey, FocusHandle>,
    status: SharedString,
    root_focus: FocusHandle,
    unload_focus: FocusHandle,
    retry_focus: FocusHandle,
    export_focus: FocusHandle,
    exporting_logs: bool,
    _ticker: Task<()>,
}

enum ExportOutcome {
    Cancelled,
    Exported {
        path: std::path::PathBuf,
        summary: log_export::ExportSummary,
    },
    Failed(String),
}

impl Dashboard {
    fn new(supervisor: Supervisor, window: &mut Window, cx: &mut Context<Self>) -> Self {
        let snapshot = supervisor.snapshot();
        let root_focus = cx.focus_handle();
        let unload_focus = cx.focus_handle().tab_index(100).tab_stop(true);
        let retry_focus = cx.focus_handle().tab_index(101).tab_stop(true);
        let export_focus = cx.focus_handle().tab_index(102).tab_stop(true);
        window.focus(&root_focus, cx);
        let ticker = cx.spawn_in(window, async move |this, cx| {
            loop {
                cx.background_executor()
                    .timer(Duration::from_millis(200))
                    .await;
                if this
                    .update_in(cx, |this, window, cx| this.refresh(window, cx))
                    .is_err()
                {
                    break;
                }
            }
        });
        Self {
            supervisor,
            snapshot,
            selected: None,
            showing_exited: None,
            last_known: HashMap::new(),
            target_focus: HashMap::new(),
            status: "自动扫描已启动".into(),
            root_focus,
            unload_focus,
            retry_focus,
            export_focus,
            exporting_logs: false,
            _ticker: ticker,
        }
    }

    fn refresh(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let previous = self.selected;
        self.snapshot = self.supervisor.snapshot();
        for target in &self.snapshot.targets {
            self.last_known.insert(target.key, target.clone());
            if !self.target_focus.contains_key(&target.key) {
                let index = self.target_focus.len() as isize + 1;
                self.target_focus.insert(
                    target.key,
                    cx.focus_handle().tab_index(index).tab_stop(true),
                );
            }
        }
        self.target_focus.retain(|key, _| {
            self.snapshot
                .targets
                .iter()
                .any(|target| target.key == *key)
        });
        if self.showing_exited.is_none()
            && previous
                .is_none_or(|key| !self.snapshot.targets.iter().any(|target| target.key == key))
        {
            self.selected = self
                .snapshot
                .targets
                .iter()
                .min_by_key(|target| target.key.pid)
                .map(|target| target.key);
        }
        let hwnd = native_hwnd(window);
        for key in self.supervisor.take_notifications() {
            if hwnd.is_some_and(win32::should_notify) {
                cx.show_system_notification(SystemNotification {
                    tag: notification_tag(key).into(),
                    title: TITLE.into(),
                    body: format!("已自动注入 isaac-ng.exe（PID {}）。", key.pid).into(),
                    actions: vec![SystemNotificationAction {
                        id: "open".into(),
                        label: "打开".into(),
                    }],
                });
            }
        }
        cx.notify();
    }

    fn focus_next(&mut self, _: &FocusNext, window: &mut Window, cx: &mut Context<Self>) {
        window.focus_next(cx);
    }

    fn focus_previous(&mut self, _: &FocusPrevious, window: &mut Window, cx: &mut Context<Self>) {
        window.focus_prev(cx);
    }

    fn start_log_export(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        if self.exporting_logs {
            return;
        }
        let documents = match win32::documents_directory() {
            Ok(path) => path,
            Err(error) => {
                self.status = format!("导出日志失败：{error:#}").into();
                cx.notify();
                return;
            }
        };
        let game_log = documents.join(log_export::GAME_LOG_RELATIVE_PATH);
        let injector_logs = self.supervisor.logs_directory();
        let suggested_name = log_export::default_bundle_name();
        let save_dialog = cx.prompt_for_new_path(&documents, Some(&suggested_name));
        self.exporting_logs = true;
        self.status = "请选择日志包保存位置…".into();
        cx.notify();

        let export = cx.background_spawn(async move {
            match save_dialog.await {
                Ok(Ok(Some(path))) => {
                    let path = log_export::with_zip_extension(path);
                    match log_export::create_log_bundle(&path, &injector_logs, &game_log) {
                        Ok(summary) => ExportOutcome::Exported { path, summary },
                        Err(error) => ExportOutcome::Failed(format!("{error:#}")),
                    }
                }
                Ok(Ok(None)) => ExportOutcome::Cancelled,
                Ok(Err(error)) => ExportOutcome::Failed(format!("无法打开保存对话框：{error:#}")),
                Err(_) => ExportOutcome::Failed("保存对话框意外关闭".into()),
            }
        });
        cx.spawn_in(window, async move |this, cx| {
            let outcome = export.await;
            let _ = this.update_in(cx, |this, _, cx| {
                this.exporting_logs = false;
                this.status = match outcome {
                    ExportOutcome::Cancelled => "已取消导出日志".into(),
                    ExportOutcome::Exported { path, summary } => {
                        let name = path.file_name().map_or_else(
                            || "日志包".to_owned(),
                            |name| name.to_string_lossy().into_owned(),
                        );
                        format!(
                            "已导出 {} 份注入器日志和游戏 log.txt：{name}",
                            summary.injector_log_count
                        )
                        .into()
                    }
                    ExportOutcome::Failed(error) => format!("导出日志失败：{error}").into(),
                };
                cx.notify();
            });
        })
        .detach();
    }
}

impl Render for Dashboard {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let selected = self.selected.and_then(|key| {
            self.snapshot
                .targets
                .iter()
                .find(|target| target.key == key)
                .or_else(|| self.last_known.get(&key))
                .cloned()
        });
        let target_rows = self
            .snapshot
            .targets
            .clone()
            .into_iter()
            .map(|target| {
                let key = target.key;
                let active = self.selected == Some(key);
                let focus = self.target_focus.get(&key).cloned().unwrap_or_else(|| {
                    let handle = cx.focus_handle().tab_stop(true);
                    self.target_focus.insert(key, handle.clone());
                    handle
                });
                div()
                    .id(format!("target-{}-{}", key.pid, key.creation_time_100ns))
                    .track_focus(&focus)
                    .px_3()
                    .py_3()
                    .rounded_sm()
                    .border_1()
                    .border_color(if active { rgb(SIGNAL) } else { rgb(RAISED) })
                    .cursor_pointer()
                    .bg(if active { rgb(RAISED) } else { rgb(PANEL) })
                    .hover(|style| style.bg(rgb(RAISED)))
                    .focus_visible(|style| style.border_2().border_color(rgb(SIGNAL)))
                    .on_click(cx.listener(move |this, _, _, cx| {
                        this.selected = Some(key);
                        this.showing_exited = None;
                        cx.notify();
                    }))
                    .on_key_down(cx.listener(move |this, event: &KeyDownEvent, _, cx| {
                        if is_activation_key(&event.keystroke.key) {
                            this.selected = Some(key);
                            this.showing_exited = None;
                            cx.stop_propagation();
                            cx.notify();
                        }
                    }))
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .justify_between()
                            .gap_2()
                            .child(
                                div()
                                    .font_family(DISPLAY_FONT)
                                    .font_weight(FontWeight::SEMIBOLD)
                                    .child(format!("ISAAC PID {}", key.pid)),
                            )
                            .child(status_dot(&target.state)),
                    )
                    .child(
                        div()
                            .mt_1()
                            .text_xs()
                            .font_family(MONO_FONT)
                            .text_color(rgb(MUTED))
                            .child(target.state.clone()),
                    )
                    .child(
                        div()
                            .mt_1()
                            .text_xs()
                            .text_color(rgb(MUTED))
                            .line_clamp(2)
                            .child(target.detail.clone()),
                    )
            })
            .collect::<Vec<_>>();
        let content = selected.as_ref().map_or_else(render_empty_state, |target| {
            render_target_content(self, target)
        });
        let export_enabled = !self.exporting_logs;
        let export_button = action_button(
            "export-logs",
            if self.exporting_logs {
                "正在导出…"
            } else {
                "导出日志"
            },
            false,
            export_enabled,
        )
        .track_focus(&self.export_focus)
        .on_click(cx.listener(|this, _, window, cx| {
            this.start_log_export(window, cx);
        }))
        .on_key_down(cx.listener(|this, event: &KeyDownEvent, window, cx| {
            if is_activation_key(&event.keystroke.key) {
                this.start_log_export(window, cx);
                cx.stop_propagation();
            }
        }));

        div()
            .id("dashboard")
            .track_focus(&self.root_focus)
            .on_action(cx.listener(Dashboard::focus_next))
            .on_action(cx.listener(Dashboard::focus_previous))
            .flex()
            .flex_col()
            .size_full()
            .font_family(BODY_FONT)
            .bg(rgb(BASALT))
            .text_color(rgb(INK))
            .child(
                div()
                    .h(px(72.))
                    .flex_shrink_0()
                    .flex()
                    .items_center()
                    .justify_between()
                    .px_5()
                    .border_b_1()
                    .border_color(rgb(RAISED))
                    .child(
                        div()
                            .flex()
                            .flex_col()
                            .child(
                                div()
                                    .font_family(DISPLAY_FONT)
                                    .font_weight(FontWeight::BOLD)
                                    .text_xl()
                                    .child("IssacOnlineSync"),
                            )
                            .child(
                                div()
                                    .text_xs()
                                    .text_color(rgb(MUTED))
                                    .child("自动注入 · bit-exact group sync monitor"),
                            ),
                    )
                    .child(
                        div()
                            .flex()
                            .items_center()
                            .gap_2()
                            .child(export_button)
                            .child(
                                div()
                                    .px_3()
                                    .py_2()
                                    .rounded_sm()
                                    .border_1()
                                    .border_color(rgb(SIGNAL))
                                    .font_family(MONO_FONT)
                                    .text_xs()
                                    .text_color(rgb(SIGNAL))
                                    .child(format!(
                                        "PROTO 5  /  ABI {}  /  IS10  /  {:08x}",
                                        IpcLayout::ABI_VERSION,
                                        IpcLayout::MAGIC
                                    )),
                            ),
                    ),
            )
            .child(
                div()
                    .flex()
                    .flex_1()
                    .min_h_0()
                    .child(
                        div()
                            .id("target-list")
                            .w(px(SIDEBAR_WIDTH))
                            .h_full()
                            .flex_shrink_0()
                            .flex()
                            .flex_col()
                            .gap_2()
                            .p_3()
                            .border_r_1()
                            .border_color(rgb(RAISED))
                            .bg(rgb(PANEL))
                            .overflow_y_scroll()
                            .child(
                                div()
                                    .mb_1()
                                    .font_family(DISPLAY_FONT)
                                    .font_weight(FontWeight::SEMIBOLD)
                                    .text_sm()
                                    .text_color(rgb(MUTED))
                                    .child(format!(
                                        "SYNC TARGETS · {}",
                                        self.snapshot.targets.len()
                                    )),
                            )
                            .children(target_rows),
                    )
                    .child(div().flex_1().min_w_0().flex().flex_col().child(content)),
            )
            .child(
                div()
                    .h(px(34.))
                    .flex_shrink_0()
                    .flex()
                    .items_center()
                    .justify_between()
                    .px_4()
                    .border_t_1()
                    .border_color(rgb(RAISED))
                    .text_xs()
                    .text_color(rgb(MUTED))
                    .child(self.snapshot.scan_summary.clone())
                    .child(self.status.clone()),
            )
    }
}

fn render_empty_state() -> Div {
    div()
        .flex_1()
        .flex()
        .items_center()
        .justify_center()
        .p_6()
        .child(
            div()
                .w(px(520.))
                .p_6()
                .rounded_md()
                .border_1()
                .border_color(rgb(RAISED))
                .bg(rgb(PANEL))
                .child(
                    div()
                        .font_family(DISPLAY_FONT)
                        .font_weight(FontWeight::BOLD)
                        .text_xl()
                        .child("等待 isaac-ng.exe"),
                )
                .child(
                    div()
                        .mt_2()
                        .text_sm()
                        .text_color(rgb(MUTED))
                        .child("启动游戏后自动注入 1.0.2 Native DLL，并记录 typed JSONL。"),
                ),
        )
}

fn render_target_content(dashboard: &Dashboard, target: &TargetView) -> Div {
    div()
        .flex_1()
        .min_h_0()
        .flex()
        .flex_col()
        .gap_3()
        .p_4()
        .child(render_target_header(dashboard, target))
        .child(render_dispatch_panel(target.snapshot.as_ref()))
        .child(render_metrics(target.snapshot.as_ref()))
        .child(
            div()
                .flex_1()
                .min_h_0()
                .flex()
                .gap_3()
                .child(render_snapshot_panel(target.snapshot.as_ref()))
                .child(render_events_panel(&target.events)),
        )
}

fn render_target_header(dashboard: &Dashboard, target: &TargetView) -> Div {
    let key = target.key;
    let is_live = dashboard
        .snapshot
        .targets
        .iter()
        .any(|candidate| candidate.key == key);
    let unload_enabled = is_live && target.loaded_dll_path.is_some();
    let retry_enabled = is_live;
    let unload_mouse = dashboard.supervisor.clone();
    let unload_keyboard = dashboard.supervisor.clone();
    let retry_mouse = dashboard.supervisor.clone();
    let retry_keyboard = dashboard.supervisor.clone();
    let unload = action_button("unload", "安全卸载", false, unload_enabled)
        .track_focus(&dashboard.unload_focus)
        .on_click(move |_, _, _| {
            if unload_enabled {
                unload_mouse.unload(key);
            }
        })
        .on_key_down(move |event, _, cx| {
            if unload_enabled && is_activation_key(&event.keystroke.key) {
                unload_keyboard.unload(key);
                cx.stop_propagation();
            }
        });
    let retry = action_button("retry", "立即重试 / 恢复自动注入", true, retry_enabled)
        .track_focus(&dashboard.retry_focus)
        .on_click(move |_, _, _| {
            if retry_enabled {
                retry_mouse.resume(key);
            }
        })
        .on_key_down(move |event, _, cx| {
            if retry_enabled && is_activation_key(&event.keystroke.key) {
                retry_keyboard.resume(key);
                cx.stop_propagation();
            }
        });

    div()
        .flex()
        .items_center()
        .justify_between()
        .gap_3()
        .child(
            div()
                .min_w_0()
                .child(
                    div()
                        .font_family(DISPLAY_FONT)
                        .font_weight(FontWeight::BOLD)
                        .text_lg()
                        .child(format!("isaac-ng.exe · PID {}", key.pid)),
                )
                .child(
                    div()
                        .mt_1()
                        .text_xs()
                        .text_color(status_color(&target.state))
                        .child(format!(
                            "{} · Native DLL {}",
                            target.state,
                            if target.loaded_dll_path.is_some() {
                                "已加载"
                            } else {
                                "未加载"
                            }
                        )),
                ),
        )
        .child(div().flex().gap_2().child(unload).child(retry))
}

fn render_dispatch_panel(snapshot: Option<&IpcSnapshot>) -> Div {
    let (payload, context) = snapshot.map_or_else(
        || {
            (
                "等待首条 dispatch".to_owned(),
                "FRAME —  ·  SLOT —  ·  PORT —  ·  OPCODE —".to_owned(),
            )
        },
        |snapshot| {
            let frame = if snapshot.last_dispatch_frame == u32::MAX {
                "—".to_owned()
            } else {
                snapshot.last_dispatch_frame.to_string()
            };
            let slot = if snapshot.last_dispatch_slot == u32::MAX {
                "—".to_owned()
            } else {
                snapshot.last_dispatch_slot.to_string()
            };
            (
                snapshot.last_dispatch_payload.display_with_bits(),
                format!(
                    "FRAME {frame}  ·  SLOT {slot}  ·  PORT {:04x}  ·  OPCODE {:04x}",
                    snapshot.last_dispatch_port, snapshot.last_dispatch_opcode
                ),
            )
        },
    );
    div()
        .h(px(88.))
        .flex_shrink_0()
        .flex()
        .rounded_sm()
        .border_1()
        .border_color(rgb(SIGNAL))
        .bg(rgb(PANEL))
        .child(div().w(px(4.)).h_full().bg(rgb(SIGNAL)))
        .child(
            div()
                .flex_1()
                .flex()
                .flex_col()
                .justify_center()
                .px_4()
                .child(
                    div()
                        .font_family(DISPLAY_FONT)
                        .font_weight(FontWeight::SEMIBOLD)
                        .text_xs()
                        .text_color(rgb(MUTED))
                        .child("LAST BIT-EXACT DISPATCH"),
                )
                .child(
                    div()
                        .mt_1()
                        .font_family(MONO_FONT)
                        .font_weight(FontWeight::SEMIBOLD)
                        .text_lg()
                        .text_color(rgb(SIGNAL))
                        .child(payload),
                )
                .child(
                    div()
                        .mt_1()
                        .font_family(MONO_FONT)
                        .text_xs()
                        .text_color(rgb(MUTED))
                        .child(context),
                ),
        )
}

fn render_metrics(snapshot: Option<&IpcSnapshot>) -> Div {
    let metrics = snapshot.map_or_else(
        || {
            [
                ("RUNTIME", "—".to_owned()),
                ("ROSTER", "—".to_owned()),
                ("ONLINE FRAME", "—".to_owned()),
                ("PACKETS S/R", "—".to_owned()),
            ]
        },
        |snapshot| {
            [
                ("RUNTIME", format!("{:?}", snapshot.runtime)),
                (
                    "ROSTER",
                    format!("S{} / {} peers", snapshot.local_slot, snapshot.peer_count),
                ),
                ("ONLINE FRAME", snapshot.online_frame.to_string()),
                (
                    "PACKETS S/R",
                    format!("{} / {}", snapshot.packets_sent, snapshot.packets_received),
                ),
            ]
        },
    );
    div().h(px(66.)).flex_shrink_0().flex().gap_2().children(
        metrics
            .into_iter()
            .map(|(label, value)| metric(label, value)),
    )
}

fn metric(label: &'static str, value: String) -> Div {
    div()
        .flex_1()
        .min_w_0()
        .p_3()
        .rounded_sm()
        .border_1()
        .border_color(rgb(RAISED))
        .bg(rgb(PANEL))
        .child(
            div()
                .font_family(DISPLAY_FONT)
                .font_weight(FontWeight::SEMIBOLD)
                .text_xs()
                .text_color(rgb(MUTED))
                .child(label),
        )
        .child(
            div()
                .mt_1()
                .font_family(MONO_FONT)
                .text_sm()
                .truncate()
                .child(value),
        )
}

fn render_snapshot_panel(snapshot: Option<&IpcSnapshot>) -> Div {
    let text = snapshot.map_or_else(
        || "尚无 snapshot。连接 1.0.2 IPC 后显示完整字段。".to_owned(),
        |snapshot| format!("{snapshot:#?}"),
    );
    panel("SNAPSHOT", "ABI 5 shared state").child(
        div()
            .id("snapshot-detail")
            .flex_1()
            .min_h_0()
            .overflow_scroll()
            .p_3()
            .font_family(MONO_FONT)
            .text_xs()
            .text_color(rgb(MUTED))
            .whitespace_nowrap()
            .child(text),
    )
}

fn render_events_panel(events: &[IpcEventRecord]) -> Div {
    let rows = events
        .iter()
        .rev()
        .take(20)
        .map(|event| {
            div()
                .py_2()
                .border_b_1()
                .border_color(rgb(RAISED))
                .font_family(MONO_FONT)
                .text_xs()
                .child(
                    div()
                        .text_color(rgb(MUTED))
                        .child(format!("#{:06}  T{:02}", event.sequence, event.event_type)),
                )
                .child(div().mt_1().text_color(rgb(INK)).child(format_event(event)))
        })
        .collect::<Vec<_>>();
    let empty = rows.is_empty();
    panel("EVENT STREAM", "latest 20 · JSONL active").child(
        div()
            .id("recent-events")
            .flex_1()
            .min_h_0()
            .overflow_y_scroll()
            .px_3()
            .when(empty, |body| {
                body.child(
                    div()
                        .py_4()
                        .text_sm()
                        .text_color(rgb(MUTED))
                        .child("当前 session 尚无事件。"),
                )
            })
            .children(rows),
    )
}

fn panel(title: &'static str, subtitle: &'static str) -> Div {
    div()
        .flex_1()
        .min_w_0()
        .min_h_0()
        .flex()
        .flex_col()
        .rounded_sm()
        .border_1()
        .border_color(rgb(RAISED))
        .bg(rgb(PANEL))
        .child(
            div()
                .h(px(38.))
                .flex_shrink_0()
                .flex()
                .items_center()
                .justify_between()
                .px_3()
                .border_b_1()
                .border_color(rgb(RAISED))
                .child(
                    div()
                        .font_family(DISPLAY_FONT)
                        .font_weight(FontWeight::SEMIBOLD)
                        .text_xs()
                        .child(title),
                )
                .child(div().text_xs().text_color(rgb(MUTED)).child(subtitle)),
        )
}

fn format_event(event: &IpcEventRecord) -> String {
    if event.payload.kind() == PayloadKind::None {
        format!("{} · {}", event.error.name(), event.message)
    } else {
        format!(
            "F{} S{} P{:04x} O{:04x} · {} · {}",
            event.operation_frame,
            event.sender_slot,
            event.port,
            event.opcode,
            event.payload.display_with_bits(),
            event.message
        )
    }
}

fn action_button(
    id: &'static str,
    label: &'static str,
    primary: bool,
    enabled: bool,
) -> Stateful<Div> {
    let button = div()
        .id(id)
        .px_3()
        .py_2()
        .rounded_sm()
        .border_1()
        .font_family(BODY_FONT)
        .text_sm()
        .focus_visible(|style| style.border_2().border_color(rgb(SIGNAL)))
        .child(label);
    if !enabled {
        button
            .border_color(rgb(RAISED))
            .bg(rgb(PANEL))
            .text_color(rgb(MUTED))
    } else if primary {
        button
            .border_color(rgb(SIGNAL))
            .bg(rgb(SIGNAL))
            .text_color(rgb(BASALT))
            .cursor_pointer()
            .hover(|style| style.bg(rgb(0xE4B365)))
            .active(|style| style.bg(rgb(0xBD8535)))
    } else {
        button
            .border_color(rgb(MUTED))
            .bg(rgb(PANEL))
            .text_color(rgb(INK))
            .cursor_pointer()
            .hover(|style| style.bg(rgb(RAISED)))
    }
}

fn status_dot(state: &str) -> Div {
    div()
        .w(px(8.))
        .h(px(8.))
        .rounded_full()
        .bg(status_color(state))
}

fn status_color(state: &str) -> Rgba {
    match state {
        "Attached" => rgb(SUCCESS),
        "ManualRetry" => rgb(DANGER),
        "RetryWaiting" | "Injecting" | "Discovered" | "Unloading" => rgb(SIGNAL),
        _ => rgb(MUTED),
    }
}

fn is_activation_key(key: &str) -> bool {
    matches!(key, "enter" | "space")
}

pub fn run() -> i32 {
    let _instance = match win32::acquire_single_instance() {
        Ok(Some(instance)) => instance,
        Ok(None) => return 0,
        Err(error) => {
            eprintln!("无法取得单实例互斥量：{error:#}");
            return 1;
        }
    };
    prepare_online_mod();
    let supervisor = match Supervisor::start() {
        Ok(supervisor) => supervisor,
        Err(error) => {
            eprintln!("无法启动 IssacOnlineSync：{error:#}");
            return 1;
        }
    };
    let shutdown = supervisor.clone();
    application().run(move |cx: &mut App| {
        cx.set_app_identity("dev.issac-online-sync.app", TITLE);
        cx.bind_keys([
            KeyBinding::new("tab", FocusNext, None),
            KeyBinding::new("shift-tab", FocusPrevious, None),
        ]);
        let bounds = Bounds::centered(None, size(px(WINDOW_WIDTH), px(WINDOW_HEIGHT)), cx);
        let closing = supervisor.clone();
        let dashboard = supervisor.clone();
        let window_handle = cx
            .open_window(
                WindowOptions {
                    window_bounds: Some(WindowBounds::Windowed(bounds)),
                    titlebar: Some(gpui::TitlebarOptions {
                        title: Some(TITLE.into()),
                        ..Default::default()
                    }),
                    is_resizable: false,
                    ..Default::default()
                },
                move |window, cx| {
                    let closing = closing.clone();
                    window.on_window_should_close(cx, move |window, _cx| {
                        closing.set_paused(true);
                        let confirmed = native_hwnd(window).is_none_or(|hwnd| {
                            win32::confirm_close(hwnd, closing.loaded_target_count())
                        });
                        if confirmed {
                            closing.shutdown(Duration::from_secs(3));
                        } else {
                            closing.set_paused(false);
                        }
                        confirmed
                    });
                    cx.new(|cx| Dashboard::new(dashboard, window, cx))
                },
            )
            .expect("无法创建 GPUI 主窗口");
        let notification_view = window_handle
            .entity(cx)
            .expect("主窗口 root view 类型错误")
            .downgrade();
        let activate_handle = window_handle;
        cx.on_system_notification_response(move |response, cx| {
            handle_notification_response(response, &notification_view, activate_handle, cx);
        });
        cx.on_window_closed(|cx, _| {
            if cx.windows().is_empty() {
                cx.quit();
            }
        })
        .detach();
        cx.activate(true);
    });
    shutdown.shutdown(Duration::from_secs(3));
    0
}

fn prepare_online_mod() {
    let path = match win32::discover_steam_game_executable() {
        Ok(path) => path,
        Err(error) => {
            win32::show_online_mod_warning(&format!(
                "无法自动定位 Steam App 250900，因此没有检查或修改游戏文件。\n\n{error:#}"
            ));
            return;
        }
    };
    let state = match online_mod::inspect_file(&path) {
        Ok(state) => state,
        Err(error) => {
            win32::show_online_mod_warning(&format!(
                "无法安全检查 isaac-ng.exe，程序没有修改游戏文件。\n\n文件：{}\n\n{error:#}",
                path.display()
            ));
            return;
        }
    };
    match online_mod_startup_action(&state) {
        OnlineModStartupAction::Silent => {}
        OnlineModStartupAction::Prompt => {
            if !win32::confirm_enable_online_mod(&path) {
                return;
            }
            match online_mod::enable_file(&path) {
                Ok(EnableOutcome::AlreadyEnabled) => {
                    win32::show_online_mod_info("联机 Mod 已经启用，无需再次修改游戏文件。");
                }
                Ok(EnableOutcome::Patched { backup_path }) => {
                    win32::show_online_mod_info(&format!(
                        "联机 Mod 已启用。\n\n原游戏文件备份：\n{}",
                        backup_path.display()
                    ));
                }
                Err(error) => {
                    win32::show_online_mod_warning(&format!(
                        "无法启用联机 Mod。请根据下方诊断确认游戏文件状态；如果已经生成备份，备份会保留。\n\n{error:#}"
                    ));
                }
            }
        }
        OnlineModStartupAction::Warn => {
            let PatchState::Unsupported(reason) = state else {
                unreachable!("warn action requires unsupported patch state");
            };
            win32::show_online_mod_warning(&format!(
                "当前 isaac-ng.exe 的机器码不受支持，程序不会猜测地址或修改文件。游戏更新后需要更新补丁特征。\n\n文件：{}\n\n{reason}",
                path.display()
            ));
        }
    }
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
enum OnlineModStartupAction {
    Silent,
    Prompt,
    Warn,
}

fn online_mod_startup_action(state: &PatchState) -> OnlineModStartupAction {
    match state {
        PatchState::Enabled => OnlineModStartupAction::Silent,
        PatchState::Disabled | PatchState::Partial => OnlineModStartupAction::Prompt,
        PatchState::Unsupported(_) => OnlineModStartupAction::Warn,
    }
}

fn handle_notification_response(
    response: SystemNotificationResponse,
    view: &gpui::WeakEntity<Dashboard>,
    window_handle: gpui::WindowHandle<Dashboard>,
    cx: &mut App,
) {
    let Some(key) = parse_notification_tag(&response.tag) else {
        return;
    };
    let _ = view.update(cx, |dashboard, cx| {
        if dashboard
            .snapshot
            .targets
            .iter()
            .any(|target| target.key == key)
        {
            dashboard.selected = Some(key);
            dashboard.showing_exited = None;
            dashboard.status = format!("已从通知选择 PID {}", key.pid).into();
        } else {
            dashboard.selected = Some(key);
            dashboard.showing_exited = Some(key);
            dashboard.status = format!("PID {} 已退出；显示最后已知状态。", key.pid).into();
        }
        cx.notify();
    });
    let _ = window_handle.update(cx, |_, window, _| {
        if let Some(hwnd) = native_hwnd(window) {
            win32::restore_and_foreground(hwnd);
        }
        window.activate_window();
    });
}

fn native_hwnd(window: &Window) -> Option<HWND> {
    match HasWindowHandle::window_handle(window).ok()?.as_raw() {
        RawWindowHandle::Win32(handle) => Some(HWND(handle.hwnd.get() as *mut c_void)),
        _ => None,
    }
}

fn notification_tag(key: ProcessKey) -> String {
    format!(
        "{NOTIFICATION_PREFIX}{}-{}",
        key.pid, key.creation_time_100ns
    )
}

fn parse_notification_tag(tag: &str) -> Option<ProcessKey> {
    let rest = tag.strip_prefix(NOTIFICATION_PREFIX)?;
    let (pid, creation) = rest.split_once('-')?;
    Some(ProcessKey {
        pid: pid.parse().ok()?,
        creation_time_100ns: creation.parse().ok()?,
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use issac_online_sync_core::{NativeErrorCode, TypedPayload};

    fn event(payload: TypedPayload) -> IpcEventRecord {
        IpcEventRecord {
            sequence: 7,
            qpc: 70,
            event_type: 45,
            state: 6,
            error: NativeErrorCode::None,
            online_frame: 400,
            message_sequence: 0,
            session_token: 9,
            peer_token: 1,
            value0: 0,
            value1: 0,
            crc32: 0,
            kind: 0,
            count: 1,
            operation_frame: 400,
            sender_slot: 1,
            recipient_slot: u32::MAX,
            port: 0x12ab,
            opcode: 2,
            payload,
            message: "Lua handler dispatched".into(),
        }
    }

    #[test]
    fn typed_event_line_preserves_port_value_and_bits() {
        let line = format_event(&event(TypedPayload::float64(1.5).unwrap()));
        assert!(line.contains("P12ab"));
        assert!(line.contains("float64 1.5 [3ff8000000000000]"));
        let line = format_event(&event(TypedPayload::int32(-1)));
        assert!(line.contains("int32 -1 [00000000ffffffff]"));
    }

    #[test]
    fn keyboard_and_status_presentations_are_stable() {
        assert!(is_activation_key("enter"));
        assert!(is_activation_key("space"));
        assert!(!is_activation_key("escape"));
        assert_eq!(status_color("Attached"), rgb(SUCCESS));
        assert_eq!(status_color("ManualRetry"), rgb(DANGER));
    }

    #[test]
    fn online_mod_startup_decisions_are_state_driven_and_non_persistent() {
        assert_eq!(
            online_mod_startup_action(&PatchState::Enabled),
            OnlineModStartupAction::Silent
        );
        assert_eq!(
            online_mod_startup_action(&PatchState::Disabled),
            OnlineModStartupAction::Prompt
        );
        assert_eq!(
            online_mod_startup_action(&PatchState::Partial),
            OnlineModStartupAction::Prompt
        );
        assert_eq!(
            online_mod_startup_action(&PatchState::Unsupported("fixture".into())),
            OnlineModStartupAction::Warn
        );
    }
}
