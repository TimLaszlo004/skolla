mod build_dir;
mod new;
mod serve;
mod templates;
mod validate;

use std::process::ExitCode;

const USAGE: &str = "\
skolla — Skolla game package CLI

USAGE:
    skolla <COMMAND> [ARGS]

COMMANDS:
    new <name> [--lang rust|python|c]   Scaffold a new game package directory
    validate [dir]                      Validate a package (manifest + referenced files)
    build-dir [dir] [--out <dir>]       Stage a package into <dir>/build and compile
                                        the wasm32 gameplay system
    serve [dir] [--port N] [--host H]   Serve a package over HTTP for the game
                                        browser (tip: serve the build dir)

EXAMPLE:
    skolla new my_game
    cd my_game
    skolla build-dir
    skolla validate
    skolla serve build

PACKAGE LAYOUT (see docs/skolla-platform-todo.md):
    skolla_package.json   package metadata (id, title, version, entry scene)
    skolla_scene.txt      scene manifest (src/core/scene_loader.h grammar)
    ui/*.rml            RmlUi documents (RCSS-styled)
    assets/*.glb        glTF 2.0 binary meshes (and audio/*.wav)
    src/game.rs|c|py    gameplay system source, compiled to game.wasm
";

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().skip(1).collect();
    match args.first().map(String::as_str) {
        Some("new") => new::run(&args[1..]),
        Some("validate") => validate::run(&args[1..]),
        Some("build-dir") => build_dir::run(&args[1..]),
        Some("serve") => serve::run(&args[1..]),
        Some("help") | Some("--help") | Some("-h") => {
            print!("{USAGE}");
            ExitCode::SUCCESS
        }
        Some("version") | Some("--version") => {
            println!("skolla-cli {}", env!("CARGO_PKG_VERSION"));
            ExitCode::SUCCESS
        }
        Some(other) => {
            eprintln!("error: unknown command `{other}`\n\n{USAGE}");
            ExitCode::from(2)
        }
        None => {
            print!("{USAGE}");
            ExitCode::from(2)
        }
    }
}
