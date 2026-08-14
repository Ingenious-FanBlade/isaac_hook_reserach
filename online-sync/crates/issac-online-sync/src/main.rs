#![windows_subsystem = "windows"]
#![deny(unsafe_op_in_unsafe_fn)]

mod cli;
mod gui;
mod helper_client;
mod log_export;
mod online_mod;
mod supervisor;
mod win32;

fn main() {
    let arguments = std::env::args_os().skip(1).collect::<Vec<_>>();
    let exit_code = if arguments.is_empty() {
        gui::run()
    } else {
        win32::attach_parent_console();
        cli::run(&arguments)
    };
    if exit_code != 0 {
        std::process::exit(exit_code);
    }
}
