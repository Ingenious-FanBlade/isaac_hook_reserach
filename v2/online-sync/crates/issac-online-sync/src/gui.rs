use std::collections::HashMap;
use std::ffi::c_void;
use std::time::Duration;

use gpui::{
    App, AppContext as _, Bounds, Context, Div, FocusHandle, FontWeight, KeyBinding, Rgba,
    SharedString, Stateful, SystemNotification, SystemNotificationAction,
    SystemNotificationResponse, Task, Window, WindowBounds, WindowOptions, actions, div,
    linear_color_stop, linear_gradient, prelude::*, px, rgb, rgba, size,
};
use gpui_platform::application;
use issac_online_sync_core::{IpcLayout, ProcessKey};
use raw_window_handle::{HasWindowHandle, RawWindowHandle};
use windows::Win32::Foundation::HWND;

use crate::supervisor::{ModelSnapshot, Supervisor, TargetView};
use crate::win32;

const TITLE: &str = "IssacOnlineSync";
const NOTIFICATION_PREFIX: &str = "issac-online-sync-injected-";
const WINDOW_WIDTH: f32 = 1120.0;
const WINDOW_HEIGHT: f32 = 760.0;
const WINDOW_MIN_WIDTH: f32 = 900.0;
const WINDOW_MIN_HEIGHT: f32 = 640.0;
const SIDEBAR_WIDTH: f32 = 270.0;

const CANVAS: u32 = 0xF5F5F7;
const SIDEBAR: u32 = 0xEEEEF0;
const SURFACE: u32 = 0xFFFFFF;
const TEXT: u32 = 0x1D1D1F;
const MUTED: u32 = 0x6E6E73;
const DIVIDER: u32 = 0xD2D2D7;
const ACCENT: u32 = 0xFA243C;
const ACCENT_HOVER: u32 = 0xE31B36;
const ACCENT_ACTIVE: u32 = 0xC91831;
const SUCCESS: u32 = 0x248A3D;
const WARNING: u32 = 0xB25000;
const DANGER: u32 = 0xC9343B;
const NEUTRAL: u32 = 0x737377;
const BODY_FONT: &str = "Segoe UI Variable";
const MONO_FONT: &str = "Cascadia Mono";

actions!(dashboard, [FocusNext, FocusPrevious]);

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
enum StatusTone {
    Success,
    Warning,
    Danger,
    Neutral,
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
struct StatusPresentation {
    label: &'static str,
    tone: StatusTone,
}

#[derive(Clone, Copy)]
enum ButtonKind {
    Primary,
    Secondary,
}

struct Dashboard {
    supervisor: Supervisor,
    snapshot: ModelSnapshot,
    selected: Option<ProcessKey>,
    showing_exited: Option<ProcessKey>,
    last_known: HashMap<ProcessKey, TargetView>,
    status: SharedString,
    root_focus: FocusHandle,
    unload_focus: FocusHandle,
    retry_focus: FocusHandle,
    _ticker: Task<()>,
}

impl Dashboard {
    fn new(supervisor: Supervisor, window: &mut Window, cx: &mut Context<Self>) -> Self {
        let snapshot = supervisor.snapshot();
        let root_focus = cx.focus_handle();
        let unload_focus = cx.focus_handle().tab_index(1).tab_stop(true);
        let retry_focus = cx.focus_handle().tab_index(2).tab_stop(true);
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
            status: "自动扫描已启动".into(),
            root_focus,
            unload_focus,
            retry_focus,
            _ticker: ticker,
        }
    }

    fn refresh(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let previous = self.selected;
        self.snapshot = self.supervisor.snapshot();
        for target in &self.snapshot.targets {
            self.last_known.insert(target.key, target.clone());
        }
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
}

impl Render for Dashboard {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        render_dashboard(self, cx)
    }
}

fn render_dashboard(dashboard: &mut Dashboard, cx: &mut Context<Dashboard>) -> Stateful<Div> {
    let selected = dashboard.selected.and_then(|key| {
        dashboard
            .snapshot
            .targets
            .iter()
            .find(|target| target.key == key)
            .or_else(|| dashboard.last_known.get(&key))
            .cloned()
    });
    let sidebar = render_sidebar(dashboard, cx);
    let content = selected.as_ref().map_or_else(render_empty_state, |target| {
        render_target_content(dashboard, target)
    });

    div()
        .id("dashboard")
        .track_focus(&dashboard.root_focus)
        .on_action(cx.listener(Dashboard::focus_next))
        .on_action(cx.listener(Dashboard::focus_previous))
        .size_full()
        .flex()
        .font_family(BODY_FONT)
        .bg(rgb(CANVAS))
        .text_color(rgb(TEXT))
        .child(sidebar)
        .child(
            div()
                .flex_1()
                .min_w_0()
                .h_full()
                .flex()
                .flex_col()
                .child(render_header(dashboard.status.clone()))
                .child(content),
        )
}

fn render_header(status: SharedString) -> Div {
    div()
        .px_6()
        .pt_5()
        .pb_3()
        .flex()
        .items_end()
        .justify_between()
        .flex_shrink_0()
        .child(
            div()
                .flex()
                .flex_col()
                .gap_1()
                .child(
                    div()
                        .text_2xl()
                        .font_weight(FontWeight::BOLD)
                        .child("自动注入"),
                )
                .child(
                    div()
                        .text_sm()
                        .text_color(rgb(MUTED))
                        .child("监控 Isaac Online 会话与 Native 同步状态"),
                ),
        )
        .child(
            div()
                .px_3()
                .py_2()
                .rounded_full()
                .bg(rgb(0xE8F5EA))
                .text_xs()
                .font_weight(FontWeight::SEMIBOLD)
                .text_color(rgb(SUCCESS))
                .child(status),
        )
}

fn render_target_rows(
    dashboard: &mut Dashboard,
    cx: &mut Context<Dashboard>,
) -> Vec<Stateful<Div>> {
    dashboard
        .snapshot
        .targets
        .iter()
        .map(|target| {
            let key = target.key;
            let active = dashboard.selected == Some(key);
            let presentation = status_presentation(&target.state);
            let peer_count = target
                .snapshot
                .as_ref()
                .map_or(0, |snapshot| snapshot.peer_count);
            div()
                .id(format!("target-{}-{}", key.pid, key.creation_time_100ns))
                .flex()
                .items_center()
                .gap_3()
                .px_3()
                .py_2()
                .rounded_lg()
                .border_1()
                .border_color(if active {
                    rgba(0xFA243C33)
                } else {
                    rgba(0x00000000)
                })
                .bg(if active {
                    rgb(SURFACE)
                } else {
                    rgba(0x00000000)
                })
                .when(active, |row| row.shadow_sm())
                .cursor_pointer()
                .hover(|style| style.bg(rgb(0xE5E5E8)))
                .on_click(cx.listener(move |this, _, _, cx| {
                    this.selected = Some(key);
                    this.showing_exited = None;
                    cx.notify();
                }))
                .child(status_art(key.pid, peer_count, presentation.tone, true))
                .child(
                    div()
                        .flex_1()
                        .min_w_0()
                        .flex()
                        .flex_col()
                        .gap_1()
                        .child(
                            div()
                                .text_sm()
                                .font_weight(FontWeight::SEMIBOLD)
                                .truncate()
                                .child("isaac-ng.exe"),
                        )
                        .child(
                            div()
                                .text_xs()
                                .text_color(rgb(MUTED))
                                .truncate()
                                .child(format!("PID {} · {}", key.pid, presentation.label)),
                        ),
                )
                .child(
                    div()
                        .w(px(7.))
                        .h(px(7.))
                        .rounded_full()
                        .bg(tone_color(presentation.tone)),
                )
        })
        .collect()
}

fn sidebar_header() -> Div {
    div()
        .px_5()
        .pt_5()
        .pb_4()
        .flex()
        .flex_col()
        .gap_1()
        .child(div().text_lg().font_weight(FontWeight::BOLD).child(TITLE))
        .child(div().text_xs().text_color(rgb(MUTED)).child(format!(
            "Protocol v4 · IPC ABI {} · 0x{:08X}",
            IpcLayout::ABI_VERSION,
            IpcLayout::MAGIC
        )))
}

fn sidebar_target_list(rows: Vec<Stateful<Div>>, count: usize) -> Div {
    let empty = rows.is_empty();
    div()
        .px_3()
        .pb_3()
        .flex_1()
        .min_h_0()
        .flex()
        .flex_col()
        .gap_2()
        .child(
            div()
                .px_2()
                .flex()
                .items_center()
                .justify_between()
                .child(
                    div()
                        .text_xs()
                        .font_weight(FontWeight::SEMIBOLD)
                        .text_color(rgb(MUTED))
                        .child("检测到的游戏"),
                )
                .child(count_pill(count)),
        )
        .child(
            div()
                .id("target-list")
                .flex_1()
                .min_h_0()
                .flex()
                .flex_col()
                .gap_1()
                .overflow_y_scroll()
                .when(empty, |list| {
                    list.child(
                        div()
                            .px_3()
                            .py_5()
                            .rounded_lg()
                            .border_1()
                            .border_color(rgb(DIVIDER))
                            .text_sm()
                            .text_color(rgb(MUTED))
                            .child("暂未检测到游戏进程"),
                    )
                })
                .children(rows),
        )
}

fn sidebar_footer(scan_summary: SharedString) -> Div {
    div()
        .border_t_1()
        .border_color(rgb(DIVIDER))
        .p_4()
        .flex()
        .flex_col()
        .gap_2()
        .child(status_line("自动扫描运行中", StatusTone::Success))
        .child(div().text_xs().text_color(rgb(MUTED)).child(scan_summary))
        .child(
            div()
                .text_xs()
                .text_color(rgb(MUTED))
                .child("自动使用程序目录中的 IsaacSyncV2.Native.dll"),
        )
}

fn render_sidebar(dashboard: &mut Dashboard, cx: &mut Context<Dashboard>) -> Div {
    let rows = render_target_rows(dashboard, cx);
    let count = dashboard.snapshot.targets.len();
    div()
        .w(px(SIDEBAR_WIDTH))
        .h_full()
        .flex_shrink_0()
        .flex()
        .flex_col()
        .bg(rgb(SIDEBAR))
        .border_r_1()
        .border_color(rgb(DIVIDER))
        .child(sidebar_header())
        .child(sidebar_target_list(rows, count))
        .child(sidebar_footer(
            dashboard.snapshot.scan_summary.clone().into(),
        ))
}

fn render_empty_state() -> Div {
    div()
        .px_6()
        .pb_5()
        .flex_1()
        .min_h_0()
        .flex()
        .items_center()
        .justify_center()
        .child(
            div()
                .w_full()
                .max_w(px(620.))
                .flex()
                .items_center()
                .gap_6()
                .p_6()
                .rounded_xl()
                .border_1()
                .border_color(rgb(DIVIDER))
                .bg(rgb(SURFACE))
                .shadow_sm()
                .child(status_art(0, 0, StatusTone::Neutral, false))
                .child(
                    div()
                        .flex_1()
                        .flex()
                        .flex_col()
                        .gap_3()
                        .child(
                            div()
                                .text_2xl()
                                .font_weight(FontWeight::BOLD)
                                .child("等待游戏启动"),
                        )
                        .child(
                            div()
                                .text_sm()
                                .text_color(rgb(MUTED))
                                .whitespace_normal()
                                .line_clamp(3)
                                .child(
                                    "启动 isaac-ng.exe 后，程序会自动检测目标、加载 Native DLL，并在这里显示同步状态。",
                                ),
                        )
                        .child(status_line("无需手动刷新", StatusTone::Success)),
                ),
        )
}

fn render_target_content(dashboard: &Dashboard, target: &TargetView) -> Div {
    div()
        .px_6()
        .pb_5()
        .flex_1()
        .min_h_0()
        .flex()
        .flex_col()
        .gap_4()
        .child(render_target_hero(dashboard, target))
        .child(render_metrics(target))
        .child(
            div()
                .flex_1()
                .min_h_0()
                .flex()
                .gap_4()
                .child(render_snapshot_panel(target))
                .child(render_events_panel(target)),
        )
}

fn render_actions(dashboard: &Dashboard, target: &TargetView) -> Div {
    let key = target.key;
    let is_live = dashboard
        .snapshot
        .targets
        .iter()
        .any(|item| item.key == key);
    let unload_enabled = is_live && target.loaded_dll_path.is_some();
    let retry_enabled = is_live;
    let unload_mouse = dashboard.supervisor.clone();
    let unload_keyboard = dashboard.supervisor.clone();
    let retry_mouse = dashboard.supervisor.clone();
    let retry_keyboard = dashboard.supervisor.clone();

    let unload = action_button("unload", "安全卸载", ButtonKind::Secondary, unload_enabled)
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
    let retry = action_button(
        "retry",
        "立即重试 / 恢复自动注入",
        ButtonKind::Primary,
        retry_enabled,
    )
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
        .gap_2()
        .child(unload)
        .child(retry)
}

fn render_target_hero(dashboard: &Dashboard, target: &TargetView) -> Div {
    let key = target.key;
    let presentation = status_presentation(&target.state);
    let peer_count = target
        .snapshot
        .as_ref()
        .map_or(0, |snapshot| snapshot.peer_count);
    let dll_status = if target.loaded_dll_path.is_some() {
        status_line("Native DLL 已加载", StatusTone::Success)
    } else {
        status_line("Native DLL 未加载", StatusTone::Neutral)
    };

    div()
        .h(px(216.))
        .flex_shrink_0()
        .flex()
        .items_stretch()
        .gap_5()
        .p_5()
        .rounded_xl()
        .border_1()
        .border_color(rgb(DIVIDER))
        .bg(rgb(SURFACE))
        .shadow_sm()
        .child(status_art(key.pid, peer_count, presentation.tone, false))
        .child(
            div()
                .flex_1()
                .min_w_0()
                .flex()
                .flex_col()
                .justify_between()
                .child(
                    div()
                        .flex()
                        .flex_col()
                        .gap_2()
                        .child(
                            div()
                                .text_xs()
                                .font_weight(FontWeight::SEMIBOLD)
                                .text_color(rgb(MUTED))
                                .child("当前目标"),
                        )
                        .child(
                            div()
                                .text_3xl()
                                .font_weight(FontWeight::BOLD)
                                .truncate()
                                .child("isaac-ng.exe"),
                        )
                        .child(
                            div()
                                .flex()
                                .items_center()
                                .gap_2()
                                .child(status_badge(&target.state))
                                .child(div().text_xs().text_color(rgb(MUTED)).truncate().child(
                                    format!(
                                        "PID {} · 创建时间 {}",
                                        key.pid, key.creation_time_100ns
                                    ),
                                )),
                        )
                        .child(
                            div()
                                .text_sm()
                                .text_color(rgb(MUTED))
                                .whitespace_normal()
                                .line_clamp(2)
                                .child(target.detail.clone()),
                        ),
                )
                .child(
                    div()
                        .flex()
                        .items_center()
                        .justify_between()
                        .gap_3()
                        .child(dll_status)
                        .child(render_actions(dashboard, target)),
                ),
        )
}

fn render_metrics(target: &TargetView) -> Div {
    let values = target.snapshot.as_ref().map_or_else(
        || {
            [
                ("运行帧", "—".to_owned(), "等待运行快照".to_owned()),
                ("Peer", "—".to_owned(), "尚无 roster".to_owned()),
                ("数据包", "—".to_owned(), "发送 / 接收".to_owned()),
                ("兼容性", "检查中".to_owned(), "尚未连接 IPC".to_owned()),
            ]
        },
        |snapshot| {
            [
                (
                    "运行帧",
                    snapshot.online_frame.to_string(),
                    snapshot.status.clone(),
                ),
                (
                    "Peer",
                    snapshot.peer_count.to_string(),
                    format!(
                        "本地 slot {} · 协调 slot {}",
                        snapshot.local_slot, snapshot.coordinator_slot
                    ),
                ),
                (
                    "数据包",
                    format!("{} / {}", snapshot.packets_sent, snapshot.packets_received),
                    "发送 / 接收".to_owned(),
                ),
                (
                    "兼容性",
                    format!("{:?}", snapshot.compatibility),
                    format!("Runtime {:?}", snapshot.runtime),
                ),
            ]
        },
    );

    div().h(px(100.)).flex_shrink_0().flex().gap_3().children(
        values
            .into_iter()
            .map(|(label, value, hint)| metric_card(label, value, hint)),
    )
}

fn metric_card(label: &'static str, value: String, hint: String) -> Div {
    div()
        .flex_1()
        .min_w_0()
        .flex()
        .flex_col()
        .justify_between()
        .p_4()
        .rounded_xl()
        .border_1()
        .border_color(rgb(DIVIDER))
        .bg(rgb(SURFACE))
        .child(
            div()
                .text_xs()
                .font_weight(FontWeight::SEMIBOLD)
                .text_color(rgb(MUTED))
                .child(label),
        )
        .child(
            div()
                .text_lg()
                .font_weight(FontWeight::BOLD)
                .truncate()
                .child(value),
        )
        .child(
            div()
                .text_xs()
                .text_color(rgb(MUTED))
                .truncate()
                .child(hint),
        )
}

fn panel_header(title: &'static str, descriptor: &'static str) -> Div {
    div()
        .px_4()
        .pt_4()
        .pb_3()
        .flex()
        .items_center()
        .justify_between()
        .border_b_1()
        .border_color(rgb(0xECECEF))
        .child(
            div()
                .text_sm()
                .font_weight(FontWeight::SEMIBOLD)
                .child(title),
        )
        .child(div().text_xs().text_color(rgb(MUTED)).child(descriptor))
}

fn render_snapshot_panel(target: &TargetView) -> Div {
    div()
        .flex_1()
        .min_w_0()
        .min_h_0()
        .flex()
        .flex_col()
        .rounded_xl()
        .border_1()
        .border_color(rgb(DIVIDER))
        .bg(rgb(SURFACE))
        .child(panel_header("运行快照", "完整 snapshot"))
        .child(
            div()
                .id("snapshot-detail")
                .flex_1()
                .min_h_0()
                .overflow_scroll()
                .p_4()
                .whitespace_nowrap()
                .font_family(MONO_FONT)
                .text_xs()
                .text_color(rgb(TEXT))
                .child(format_debug_snapshot(target.snapshot.as_ref())),
        )
}

fn render_events_panel(target: &TargetView) -> Div {
    let rows = target
        .events
        .iter()
        .rev()
        .take(20)
        .map(|event| {
            div()
                .flex()
                .items_start()
                .gap_2()
                .py_2()
                .border_b_1()
                .border_color(rgb(0xECECEF))
                .child(
                    div()
                        .w(px(64.))
                        .flex_shrink_0()
                        .font_family(MONO_FONT)
                        .text_xs()
                        .text_color(rgb(MUTED))
                        .child(format!("#{}", event.sequence)),
                )
                .child(
                    div()
                        .px_2()
                        .py_1()
                        .rounded_full()
                        .bg(rgb(0xF0F0F3))
                        .font_family(MONO_FONT)
                        .text_xs()
                        .text_color(rgb(MUTED))
                        .child(format!("T{}", event.event_type)),
                )
                .child(
                    div()
                        .flex_1()
                        .min_w_0()
                        .text_xs()
                        .text_color(rgb(TEXT))
                        .whitespace_normal()
                        .child(event.message.clone()),
                )
        })
        .collect::<Vec<_>>();
    let empty = rows.is_empty();

    div()
        .flex_1()
        .min_w_0()
        .min_h_0()
        .flex()
        .flex_col()
        .rounded_xl()
        .border_1()
        .border_color(rgb(DIVIDER))
        .bg(rgb(SURFACE))
        .child(panel_header("最近事件", "最近 20 条"))
        .child(
            div()
                .id("recent-events")
                .flex_1()
                .min_h_0()
                .overflow_y_scroll()
                .px_4()
                .pb_3()
                .when(empty, |body| {
                    body.child(
                        div()
                            .py_5()
                            .text_sm()
                            .text_color(rgb(MUTED))
                            .child("当前会话尚无事件"),
                    )
                })
                .children(rows),
        )
}

fn status_art(pid: u32, peer_count: u32, tone: StatusTone, compact: bool) -> Div {
    let (from, to) = tone_gradient(tone);
    let art_size = if compact { 42. } else { 146. };
    let bars = [16., 29., 22., 36.]
        .into_iter()
        .enumerate()
        .map(|(index, height)| {
            let active = index < peer_count.min(4) as usize;
            div()
                .w(if compact { px(3.) } else { px(6.) })
                .h(if compact { px(height / 3.) } else { px(height) })
                .rounded_full()
                .bg(if active {
                    rgb(0xFFFFFF)
                } else {
                    rgba(0xFFFFFF59)
                })
        })
        .collect::<Vec<_>>();

    div()
        .w(px(art_size))
        .h(px(art_size))
        .flex_shrink_0()
        .flex()
        .flex_col()
        .justify_between()
        .p(if compact { px(7.) } else { px(16.) })
        .rounded_xl()
        .bg(linear_gradient(
            135.,
            linear_color_stop(from, 0.),
            linear_color_stop(to, 1.),
        ))
        .text_color(rgb(0xFFFFFF))
        .shadow_md()
        .when(!compact, |art| {
            art.child(
                div()
                    .text_xs()
                    .font_weight(FontWeight::BOLD)
                    .child("SYNC TARGET"),
            )
            .child(
                div()
                    .font_family(MONO_FONT)
                    .text_3xl()
                    .font_weight(FontWeight::BOLD)
                    .child(if pid == 0 {
                        "—".to_owned()
                    } else {
                        format!("{:04}", pid % 10_000)
                    }),
            )
        })
        .child(
            div()
                .flex()
                .items_end()
                .gap(if compact { px(2.) } else { px(5.) })
                .children(bars),
        )
}

fn count_pill(count: usize) -> Div {
    div()
        .px_2()
        .py_1()
        .rounded_full()
        .bg(rgb(0xDEDEE2))
        .text_xs()
        .text_color(rgb(MUTED))
        .child(count.to_string())
}

fn status_line(label: &'static str, tone: StatusTone) -> Div {
    div()
        .flex()
        .items_center()
        .gap_2()
        .text_xs()
        .font_weight(FontWeight::SEMIBOLD)
        .text_color(tone_color(tone))
        .child(
            div()
                .w(px(7.))
                .h(px(7.))
                .rounded_full()
                .bg(tone_color(tone)),
        )
        .child(label)
}

fn status_badge(state: &str) -> Div {
    let presentation = status_presentation(state);
    div()
        .flex_shrink_0()
        .flex()
        .items_center()
        .gap_2()
        .px_3()
        .py_1()
        .rounded_full()
        .bg(tone_soft_color(presentation.tone))
        .text_xs()
        .font_weight(FontWeight::SEMIBOLD)
        .text_color(tone_color(presentation.tone))
        .child(
            div()
                .w(px(6.))
                .h(px(6.))
                .rounded_full()
                .bg(tone_color(presentation.tone)),
        )
        .child(format!("{} · {state}", presentation.label))
}

fn action_button(
    id: &'static str,
    label: &'static str,
    kind: ButtonKind,
    enabled: bool,
) -> Stateful<Div> {
    let button = div()
        .id(id)
        .px_4()
        .py_2()
        .rounded_full()
        .border_1()
        .text_sm()
        .font_weight(FontWeight::SEMIBOLD)
        .focus_visible(|style| style.border_2().border_color(rgb(TEXT)))
        .child(label);

    match (kind, enabled) {
        (ButtonKind::Primary, true) => button
            .border_color(rgb(ACCENT))
            .bg(rgb(ACCENT))
            .text_color(rgb(0xFFFFFF))
            .cursor_pointer()
            .hover(|style| style.bg(rgb(ACCENT_HOVER)).border_color(rgb(ACCENT_HOVER)))
            .active(|style| {
                style
                    .bg(rgb(ACCENT_ACTIVE))
                    .border_color(rgb(ACCENT_ACTIVE))
            }),
        (ButtonKind::Secondary, true) => button
            .border_color(rgb(DIVIDER))
            .bg(rgb(SURFACE))
            .text_color(rgb(TEXT))
            .cursor_pointer()
            .hover(|style| style.bg(rgb(0xECECEF)))
            .active(|style| style.bg(rgb(0xDEDEE2))),
        (ButtonKind::Primary, false) | (ButtonKind::Secondary, false) => button
            .border_color(rgb(0xDEDEE2))
            .bg(rgb(0xECECEF))
            .text_color(rgb(0xA2A2A7))
            .cursor_default(),
    }
}

fn status_presentation(state: &str) -> StatusPresentation {
    match state {
        "Attached" => StatusPresentation {
            label: "已连接",
            tone: StatusTone::Success,
        },
        "Injecting" => StatusPresentation {
            label: "正在注入",
            tone: StatusTone::Warning,
        },
        "RetryWaiting" => StatusPresentation {
            label: "等待重试",
            tone: StatusTone::Warning,
        },
        "Discovered" => StatusPresentation {
            label: "已发现",
            tone: StatusTone::Warning,
        },
        "Unloading" => StatusPresentation {
            label: "正在卸载",
            tone: StatusTone::Warning,
        },
        "ManualRetry" => StatusPresentation {
            label: "需要处理",
            tone: StatusTone::Danger,
        },
        "Suppressed" => StatusPresentation {
            label: "已安全卸载",
            tone: StatusTone::Neutral,
        },
        state if state.contains("Failed") || state.contains("Error") => StatusPresentation {
            label: "运行失败",
            tone: StatusTone::Danger,
        },
        _ => StatusPresentation {
            label: "等待状态",
            tone: StatusTone::Neutral,
        },
    }
}

fn tone_color(tone: StatusTone) -> Rgba {
    match tone {
        StatusTone::Success => rgb(SUCCESS),
        StatusTone::Warning => rgb(WARNING),
        StatusTone::Danger => rgb(DANGER),
        StatusTone::Neutral => rgb(NEUTRAL),
    }
}

fn tone_soft_color(tone: StatusTone) -> Rgba {
    match tone {
        StatusTone::Success => rgb(0xE8F5EA),
        StatusTone::Warning => rgb(0xFFF1DD),
        StatusTone::Danger => rgb(0xFCE8E9),
        StatusTone::Neutral => rgb(0xECECEF),
    }
}

fn tone_gradient(tone: StatusTone) -> (Rgba, Rgba) {
    match tone {
        StatusTone::Success => (rgb(0x34C759), rgb(0x007AFF)),
        StatusTone::Warning => (rgb(0xFF9F0A), rgb(0xFF375F)),
        StatusTone::Danger => (rgb(0xFF375F), rgb(0xAF52DE)),
        StatusTone::Neutral => (rgb(0x8E8E93), rgb(0x5E5CE6)),
    }
}

fn format_debug_snapshot<T: std::fmt::Debug>(snapshot: Option<&T>) -> String {
    snapshot.map_or_else(
        || "尚无运行快照。连接 IPC 后将在这里显示完整字段。".to_owned(),
        |value| format!("{value:#?}"),
    )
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
                    window_min_size: Some(size(px(WINDOW_MIN_WIDTH), px(WINDOW_MIN_HEIGHT))),
                    titlebar: Some(gpui::TitlebarOptions {
                        title: Some(TITLE.into()),
                        ..Default::default()
                    }),
                    is_resizable: true,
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

    #[test]
    fn maps_runtime_states_to_stable_labels_and_tones() {
        assert_eq!(
            status_presentation("Attached"),
            StatusPresentation {
                label: "已连接",
                tone: StatusTone::Success,
            }
        );
        assert_eq!(
            status_presentation("RetryWaiting").tone,
            StatusTone::Warning
        );
        assert_eq!(status_presentation("ManualRetry").tone, StatusTone::Danger);
        assert_eq!(status_presentation("Suppressed").tone, StatusTone::Neutral);
        assert_eq!(status_presentation("FailedFatal").tone, StatusTone::Danger);
    }

    #[test]
    fn formats_present_and_missing_snapshots() {
        assert_eq!(format_debug_snapshot(Some(&42_u32)), "42");
        assert!(format_debug_snapshot::<u32>(None).contains("尚无运行快照"));
    }

    #[test]
    fn recognizes_keyboard_activation_keys() {
        assert!(is_activation_key("enter"));
        assert!(is_activation_key("space"));
        assert!(!is_activation_key("escape"));
    }
}
