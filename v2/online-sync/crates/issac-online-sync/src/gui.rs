use std::collections::HashMap;
use std::ffi::c_void;
use std::time::Duration;

use gpui::{
    App, AppContext as _, Bounds, Context, Div, SharedString, Stateful, SystemNotification,
    SystemNotificationAction, SystemNotificationResponse, Task, Window, WindowBounds,
    WindowOptions, div, prelude::*, px, rgb, size,
};
use gpui_platform::application;
use issac_online_sync_core::{IpcLayout, ProcessKey};
use raw_window_handle::{HasWindowHandle, RawWindowHandle};
use windows::Win32::Foundation::HWND;

use crate::supervisor::{ModelSnapshot, Supervisor, TargetView};
use crate::win32;

const TITLE: &str = "IssacOnlineSync";
const NOTIFICATION_PREFIX: &str = "issac-online-sync-injected-";
const WINDOW_WIDTH: f32 = 820.0;
const WINDOW_HEIGHT: f32 = 720.0;

struct Dashboard {
    supervisor: Supervisor,
    snapshot: ModelSnapshot,
    selected: Option<ProcessKey>,
    showing_exited: Option<ProcessKey>,
    last_known: HashMap<ProcessKey, TargetView>,
    status: SharedString,
    _ticker: Task<()>,
}

impl Dashboard {
    fn new(supervisor: Supervisor, window: &mut Window, cx: &mut Context<Self>) -> Self {
        let snapshot = supervisor.snapshot();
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
}

impl Render for Dashboard {
    fn render(&mut self, _window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let selected = self.selected.and_then(|key| {
            self.snapshot
                .targets
                .iter()
                .find(|target| target.key == key)
                .or_else(|| self.last_known.get(&key))
        });
        let target_rows = self.snapshot.targets.iter().map(|target| {
            let key = target.key;
            let active = self.selected == Some(key);
            div()
                .id(format!("target-{}-{}", key.pid, key.creation_time_100ns))
                .px_3()
                .py_2()
                .rounded_md()
                .cursor_pointer()
                .bg(if active { rgb(0x334155) } else { rgb(0x1e293b) })
                .hover(|style| style.bg(rgb(0x475569)))
                .on_click(cx.listener(move |this, _, _, cx| {
                    this.selected = Some(key);
                    this.showing_exited = None;
                    cx.notify();
                }))
                .child(format!(
                    "PID {} · {}\n{}",
                    key.pid, target.state, target.detail
                ))
        });
        let detail = selected.map_or_else(
            || "等待 isaac-ng.exe 启动。".to_owned(),
            |target| {
                let snapshot = target
                    .snapshot
                    .as_ref()
                    .map_or_else(|| "尚无 snapshot".into(), |value| format!("{value:#?}"));
                let events = target
                    .events
                    .iter()
                    .rev()
                    .take(20)
                    .map(|event| format!("#{} T{} {}", event.sequence, event.event_type, event.message))
                    .collect::<Vec<_>>()
                    .join("\n");
                format!(
                    "目标：isaac-ng.exe（PID {}）\n创建时间：{}\nNative DLL：{}\nJSONL：当前 session 持续记录\n\n完整 snapshot\n{}\n\n最近事件\n{}",
                    target.key.pid,
                    target.key.creation_time_100ns,
                    target
                        .loaded_dll_path
                        .as_ref()
                        .map_or("未加载", |_| "已加载"),
                    snapshot,
                    events
                )
            },
        );
        let selected_key = self.selected;
        let supervisor_unload = self.supervisor.clone();
        let supervisor_resume = self.supervisor.clone();

        div()
            .flex()
            .flex_col()
            .size_full()
            .bg(rgb(0x0f172a))
            .text_color(rgb(0xe2e8f0))
            .p_3()
            .gap_2()
            .child(div().text_2xl().child(TITLE))
            .child(div().text_sm().text_color(rgb(0x94a3b8)).child(format!(
                "Native protocol v4 · IPC ABI {} · magic 0x{:08X} · IsaacSyncV2.Native.dll",
                IpcLayout::ABI_VERSION,
                IpcLayout::MAGIC
            )))
            .child(
                div()
                    .text_sm()
                    .child("DLL：自动使用程序同目录的 IsaacSyncV2.Native.dll"),
            )
            .child(
                div()
                    .flex()
                    .gap_2()
                    .flex_1()
                    .min_h_0()
                    .child(
                        div()
                            .id("target-list")
                            .w(px(240.))
                            .flex()
                            .flex_col()
                            .gap_2()
                            .overflow_y_scroll()
                            .children(target_rows),
                    )
                    .child(
                        div()
                            .flex_1()
                            .min_w_0()
                            .flex()
                            .flex_col()
                            .gap_2()
                            .child(
                                div()
                                    .flex()
                                    .gap_2()
                                    .child(button("unload", "安全卸载").on_click(move |_, _, _| {
                                        if let Some(key) = selected_key {
                                            supervisor_unload.unload(key);
                                        }
                                    }))
                                    .child(button("retry", "立即重试 / 恢复自动注入").on_click(
                                        move |_, _, _| {
                                            if let Some(key) = selected_key {
                                                supervisor_resume.resume(key);
                                            }
                                        },
                                    )),
                            )
                            .child(
                                div()
                                    .id("target-detail")
                                    .flex_1()
                                    .overflow_y_scroll()
                                    .p_3()
                                    .rounded_md()
                                    .bg(rgb(0x111827))
                                    .text_sm()
                                    .child(detail),
                            ),
                    ),
            )
            .child(div().text_sm().child(self.status.clone()))
            .child(
                div()
                    .text_xs()
                    .text_color(rgb(0x94a3b8))
                    .child(self.snapshot.scan_summary.clone()),
            )
    }
}

fn button(id: &'static str, label: &'static str) -> Stateful<Div> {
    div()
        .id(id)
        .px_3()
        .py_2()
        .rounded_md()
        .bg(rgb(0x2563eb))
        .hover(|style| style.bg(rgb(0x3b82f6)))
        .active(|style| style.bg(rgb(0x1d4ed8)))
        .cursor_pointer()
        .child(label)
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
