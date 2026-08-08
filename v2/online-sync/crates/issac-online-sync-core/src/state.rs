use std::collections::{BTreeMap, BTreeSet};
use std::path::PathBuf;
use std::time::Duration;

use crate::RetryClass;

#[derive(Clone, Copy, Debug, Eq, Hash, Ord, PartialEq, PartialOrd)]
pub struct ProcessKey {
    pub pid: u32,
    pub creation_time_100ns: u64,
}

#[derive(Clone, Debug, Eq, PartialEq)]
pub struct DiscoveredProcess {
    pub key: ProcessKey,
    pub image_path: PathBuf,
}

#[derive(Clone, Debug, Eq, PartialEq)]
pub enum TargetState {
    Discovered {
        discovered_at_ms: u64,
    },
    Injecting {
        task_id: u64,
        started_at_ms: u64,
    },
    Attached,
    RetryWaiting {
        retry: RetryClass,
        failures: u32,
        retry_at_ms: Option<u64>,
        code: String,
        message: String,
        win32_error: Option<u32>,
    },
    Suppressed {
        since_ms: u64,
        reason: String,
    },
    Exited,
}

#[derive(Clone, Debug, Eq, PartialEq)]
pub struct TargetRecord {
    pub key: ProcessKey,
    pub image_path: PathBuf,
    pub state: TargetState,
    pub next_task_id: u64,
}

#[derive(Clone, Debug, Eq, PartialEq)]
pub struct TargetFailure {
    pub retry: RetryClass,
    pub failures: u32,
    pub code: String,
    pub message: String,
    pub win32_error: Option<u32>,
}

#[derive(Clone, Debug, Eq, PartialEq)]
pub enum ReconcileAction {
    Inspect(ProcessKey),
    Remove(ProcessKey),
}

#[derive(Default)]
pub struct Reconciler {
    targets: BTreeMap<ProcessKey, TargetRecord>,
}

impl Reconciler {
    #[must_use]
    pub fn targets(&self) -> &BTreeMap<ProcessKey, TargetRecord> {
        &self.targets
    }

    pub fn apply_scan(
        &mut self,
        discovered: &[DiscoveredProcess],
        now_ms: u64,
    ) -> Vec<ReconcileAction> {
        let live = discovered
            .iter()
            .map(|item| item.key)
            .collect::<BTreeSet<_>>();
        let mut actions = Vec::new();
        for (key, target) in &mut self.targets {
            if !live.contains(key) && target.state != TargetState::Exited {
                target.state = TargetState::Exited;
                actions.push(ReconcileAction::Remove(*key));
            }
        }
        self.targets
            .retain(|_, target| target.state != TargetState::Exited);

        for process in discovered {
            let target = self
                .targets
                .entry(process.key)
                .or_insert_with(|| TargetRecord {
                    key: process.key,
                    image_path: process.image_path.clone(),
                    state: TargetState::Discovered {
                        discovered_at_ms: now_ms,
                    },
                    next_task_id: 1,
                });
            target.image_path.clone_from(&process.image_path);
            let inspect = match target.state {
                TargetState::Discovered { .. } => true,
                TargetState::RetryWaiting {
                    retry: RetryClass::Automatic,
                    retry_at_ms: Some(retry_at),
                    ..
                } => now_ms >= retry_at,
                TargetState::Injecting { .. }
                | TargetState::Attached
                | TargetState::RetryWaiting { .. }
                | TargetState::Suppressed { .. }
                | TargetState::Exited => false,
            };
            if inspect {
                actions.push(ReconcileAction::Inspect(process.key));
            }
        }
        actions
    }

    pub fn begin_task(&mut self, key: ProcessKey, now_ms: u64) -> Option<u64> {
        let target = self.targets.get_mut(&key)?;
        if matches!(
            target.state,
            TargetState::Injecting { .. } | TargetState::Attached
        ) {
            return None;
        }
        let task_id = target.next_task_id;
        target.next_task_id = target.next_task_id.saturating_add(1);
        target.state = TargetState::Injecting {
            task_id,
            started_at_ms: now_ms,
        };
        Some(task_id)
    }

    #[must_use]
    pub fn task_is_current(&self, key: ProcessKey, task_id: u64) -> bool {
        self.targets.get(&key).is_some_and(|target| {
            matches!(target.state, TargetState::Injecting { task_id: current, .. } if current == task_id)
        })
    }

    pub fn mark_attached(&mut self, key: ProcessKey, task_id: u64) -> bool {
        if !self.task_is_current(key, task_id) {
            return false;
        }
        self.targets.get_mut(&key).unwrap().state = TargetState::Attached;
        true
    }

    pub fn mark_failure(
        &mut self,
        key: ProcessKey,
        task_id: u64,
        now_ms: u64,
        failure: TargetFailure,
    ) -> bool {
        if !self.task_is_current(key, task_id) {
            return false;
        }
        let retry_at_ms = (failure.retry == RetryClass::Automatic)
            .then(|| now_ms.saturating_add(retry_delay(failure.failures).as_millis() as u64));
        self.targets.get_mut(&key).unwrap().state = TargetState::RetryWaiting {
            retry: failure.retry,
            failures: failure.failures,
            retry_at_ms,
            code: failure.code,
            message: failure.message,
            win32_error: failure.win32_error,
        };
        true
    }

    pub fn suppress(&mut self, key: ProcessKey, now_ms: u64, reason: impl Into<String>) -> bool {
        let Some(target) = self.targets.get_mut(&key) else {
            return false;
        };
        target.state = TargetState::Suppressed {
            since_ms: now_ms,
            reason: reason.into(),
        };
        true
    }

    pub fn resume(&mut self, key: ProcessKey, now_ms: u64) -> bool {
        let Some(target) = self.targets.get_mut(&key) else {
            return false;
        };
        if !matches!(target.state, TargetState::Suppressed { .. }) {
            return false;
        }
        target.state = TargetState::Discovered {
            discovered_at_ms: now_ms,
        };
        true
    }

    pub fn reset_automatic_backoff(&mut self, now_ms: u64) {
        for target in self.targets.values_mut() {
            if matches!(
                target.state,
                TargetState::RetryWaiting {
                    retry: RetryClass::Automatic,
                    ..
                }
            ) {
                target.state = TargetState::Discovered {
                    discovered_at_ms: now_ms,
                };
            }
        }
    }
}

#[must_use]
pub fn retry_delay(failure: u32) -> Duration {
    Duration::from_secs(match failure {
        0 | 1 => 1,
        2 => 2,
        3 => 4,
        4 => 8,
        5 => 16,
        _ => 30,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    fn process(pid: u32, creation: u64) -> DiscoveredProcess {
        DiscoveredProcess {
            key: ProcessKey {
                pid,
                creation_time_100ns: creation,
            },
            image_path: PathBuf::from(format!(r"C:\game\{pid}\isaac-ng.exe")),
        }
    }

    #[test]
    fn backoff_is_capped_at_thirty_seconds() {
        let seconds = (1..=8)
            .map(|failure| retry_delay(failure).as_secs())
            .collect::<Vec<_>>();
        assert_eq!(seconds, [1, 2, 4, 8, 16, 30, 30, 30]);
    }

    #[test]
    fn scans_deduplicate_and_pid_reuse_is_a_new_target() {
        let mut reconciler = Reconciler::default();
        let first = process(20, 100);
        assert_eq!(
            reconciler.apply_scan(std::slice::from_ref(&first), 0),
            [ReconcileAction::Inspect(first.key)]
        );
        let task = reconciler.begin_task(first.key, 0).unwrap();
        assert!(
            reconciler
                .apply_scan(std::slice::from_ref(&first), 500)
                .is_empty()
        );
        assert!(reconciler.mark_attached(first.key, task));

        let reused = process(20, 200);
        let actions = reconciler.apply_scan(std::slice::from_ref(&reused), 1_000);
        assert!(actions.contains(&ReconcileAction::Remove(first.key)));
        assert!(actions.contains(&ReconcileAction::Inspect(reused.key)));
    }

    #[test]
    fn suppression_survives_scans_and_is_cleared_by_resume() {
        let mut reconciler = Reconciler::default();
        let item = process(42, 100);
        reconciler.apply_scan(std::slice::from_ref(&item), 0);
        assert!(reconciler.suppress(item.key, 1, "用户安全卸载"));
        assert!(
            reconciler
                .apply_scan(std::slice::from_ref(&item), 2_000)
                .is_empty()
        );
        assert!(reconciler.resume(item.key, 2_001));
        assert_eq!(
            reconciler.apply_scan(std::slice::from_ref(&item), 2_002),
            [ReconcileAction::Inspect(item.key)]
        );
    }

    #[test]
    fn simultaneous_targets_and_stale_task_results_are_isolated() {
        let mut reconciler = Reconciler::default();
        let first = process(30, 100);
        let second = process(20, 200);
        let actions = reconciler.apply_scan(&[first.clone(), second.clone()], 0);
        assert_eq!(actions.len(), 2);
        assert!(actions.contains(&ReconcileAction::Inspect(first.key)));
        assert!(actions.contains(&ReconcileAction::Inspect(second.key)));
        let first_task = reconciler.begin_task(first.key, 1).unwrap();
        let second_task = reconciler.begin_task(second.key, 1).unwrap();
        assert!(!reconciler.mark_attached(first.key, first_task + 1));
        assert!(reconciler.mark_attached(second.key, second_task));
        assert!(reconciler.mark_failure(
            first.key,
            first_task,
            10,
            TargetFailure {
                retry: RetryClass::Automatic,
                failures: 3,
                code: "temporary".into(),
                message: "retry".into(),
                win32_error: Some(5),
            }
        ));
        assert!(
            reconciler
                .apply_scan(&[first.clone(), second.clone()], 4_009)
                .is_empty()
        );
        assert_eq!(
            reconciler.apply_scan(&[first, second], 4_010),
            [ReconcileAction::Inspect(ProcessKey {
                pid: 30,
                creation_time_100ns: 100,
            })]
        );
    }

    #[test]
    fn dll_path_change_resets_only_automatic_backoff() {
        let mut reconciler = Reconciler::default();
        let automatic = process(10, 1);
        let manual = process(11, 2);
        reconciler.apply_scan(&[automatic.clone(), manual.clone()], 0);
        let automatic_task = reconciler.begin_task(automatic.key, 0).unwrap();
        let manual_task = reconciler.begin_task(manual.key, 0).unwrap();
        assert!(reconciler.mark_failure(
            automatic.key,
            automatic_task,
            0,
            TargetFailure {
                retry: RetryClass::Automatic,
                failures: 6,
                code: "a".into(),
                message: "a".into(),
                win32_error: None,
            }
        ));
        assert!(reconciler.mark_failure(
            manual.key,
            manual_task,
            0,
            TargetFailure {
                retry: RetryClass::Manual,
                failures: 1,
                code: "m".into(),
                message: "m".into(),
                win32_error: None,
            }
        ));
        reconciler.reset_automatic_backoff(50);
        assert!(matches!(
            reconciler.targets()[&automatic.key].state,
            TargetState::Discovered {
                discovered_at_ms: 50
            }
        ));
        assert!(matches!(
            reconciler.targets()[&manual.key].state,
            TargetState::RetryWaiting {
                retry: RetryClass::Manual,
                ..
            }
        ));
    }
}
