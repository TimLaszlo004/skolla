use crate::validate;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::{Command, ExitCode};

pub fn run(args: &[String]) -> ExitCode {
    let mut pkg: PathBuf = PathBuf::from(".");
    let mut out: Option<PathBuf> = None;
    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--out" => match args.get(i + 1) {
                Some(o) => {
                    out = Some(PathBuf::from(o));
                    i += 2;
                }
                None => {
                    eprintln!("error: --out requires a directory");
                    return ExitCode::from(2);
                }
            },
            s if !s.starts_with("--") => {
                pkg = PathBuf::from(s);
                i += 1;
            }
            other => {
                eprintln!("error: unexpected argument `{other}`");
                return ExitCode::from(2);
            }
        }
    }

    if !pkg.join("skolla_scene.txt").is_file() {
        eprintln!("error: no skolla_scene.txt in {}", pkg.display());
        return ExitCode::from(1);
    }
    let out = out.unwrap_or_else(|| pkg.join("build"));
    if let (Ok(a), Ok(b)) = (pkg.canonicalize(), out.canonicalize()) {
        if a == b {
            eprintln!("error: output directory must not be the package directory itself");
            return ExitCode::from(2);
        }
    }

    if out.exists() {
        if let Err(e) = fs::remove_dir_all(&out) {
            eprintln!("error: cannot clean {}: {e}", out.display());
            return ExitCode::from(1);
        }
    }
    if let Err(e) = fs::create_dir_all(&out) {
        eprintln!("error: cannot create {}: {e}", out.display());
        return ExitCode::from(1);
    }

    let mut ok = true;

    for file in ["skolla_scene.txt", "skolla_package.json"] {
        let src = pkg.join(file);
        if src.is_file() {
            copy_file(&src, &out.join(file));
        }
    }
    for dir in ["ui", "assets", "audio"] {
        let src = pkg.join(dir);
        if src.is_dir() {
            if let Err(e) = copy_dir(&src, &out.join(dir)) {
                eprintln!("error: copying {dir}: {e}");
                ok = false;
            }
        }
    }

    let wasm_out = pkg.join("game.wasm");
    let compiled = compile_system(&pkg, &wasm_out);
    if !compiled && wasm_out.exists() {
        let _ = fs::remove_file(&wasm_out);
    }
    if !compiled {
        for entry in fs::read_dir(&pkg).into_iter().flatten().flatten() {
            let p = entry.path();
            if p.extension().and_then(|e| e.to_str()) == Some("wasm") && p.is_file() {
                copy_file(&p, &out.join(p.file_name().unwrap()));
                break;
            }
        }
    } else {
        copy_file(&wasm_out, &out.join("game.wasm"));
    }

    let (files, bytes) = dir_stats(&out);
    if files == 0 {
        eprintln!("error: build dir is empty");
        return ExitCode::from(1);
    }

    println!("staged {} files ({}) into {}", files, human_bytes(bytes), out.display());

    let report = validate::validate(&out);
    for e in &report.errors {
        eprintln!("error: {e}");
    }
    for w in &report.warnings {
        println!("warning: {w}");
    }
    if !report.errors.is_empty() {
        eprintln!("build staged but validation failed ({} errors)", report.errors.len());
        return ExitCode::from(1);
    }
    if !ok {
        return ExitCode::from(1);
    }
    println!("next: skolla serve {}", out.display());
    ExitCode::SUCCESS
}

fn compile_system(pkg: &Path, wasm_out: &Path) -> bool {
    let rs = pkg.join("src/game.rs");
    let c = pkg.join("src/game.c");
    let py = pkg.join("src/game.py");

    if rs.is_file() {
        let output = Command::new("rustc")
            .args([
                "--edition",
                "2021",
                "--target",
                "wasm32-unknown-unknown",
                "-O",
                "--crate-type",
                "cdylib",
                "src/game.rs",
                "-o",
            ])
            .arg(wasm_out)
            .current_dir(pkg)
            .output();
        match output {
            Ok(o) if o.status.success() => {
                println!("compiled src/game.rs -> {}", wasm_out.display());
                return true;
            }
            Ok(o) => {
                eprint!("{}", String::from_utf8_lossy(&o.stderr));
                let stderr = String::from_utf8_lossy(&o.stderr);
                if stderr.contains("wasm32-unknown-unknown") {
                    eprintln!("error: rustc failed; missing target? `rustup target add wasm32-unknown-unknown`");
                } else {
                    eprintln!("error: rustc failed to compile src/game.rs");
                }
            }
            Err(_) => eprintln!("error: rustc not found (needed to compile src/game.rs)"),
        }
        return false;
    }

    if c.is_file() {
        let Some(engine_root) = find_engine_root(pkg) else {
            eprintln!("error: cannot locate the engine repository for wasm_abi.h (set SKOLLA_ENGINE_ROOT)");
            return false;
        };
        let output = Command::new("clang")
            .args([
                "--target=wasm32",
                "-std=c11",
                "-O2",
                "-ffreestanding",
                "-fno-builtin",
                "-Wall",
                "-Wextra",
                "-nostdlib",
                "-Wl,--no-entry",
                "-I",
            ])
            .arg(engine_root.join("include"))
            .arg("-I")
            .arg(engine_root.join("src"))
            .arg("src/game.c")
            .arg("-o")
            .arg(wasm_out)
            .current_dir(pkg)
            .output();
        match output {
            Ok(o) if o.status.success() => {
                println!("compiled src/game.c -> {}", wasm_out.display());
                return true;
            }
            Ok(o) => eprint!("{}", String::from_utf8_lossy(&o.stderr)),
            Err(_) => eprintln!("error: clang not found (needed to compile src/game.c)"),
        }
        return false;
    }

    if py.is_file() {
        eprintln!("warning: Python -> wasm32 compilation is not available yet; see docs/skolla-platform-todo.md");
        return false;
    }

    eprintln!("warning: no gameplay system found in src/ (game.rs, game.c or game.py)");
    false
}

fn find_engine_root(pkg: &Path) -> Option<PathBuf> {
    if let Ok(root) = std::env::var("SKOLLA_ENGINE_ROOT") {
        let root = PathBuf::from(root);
        if root.join("src/wasm/wasm_abi.h").is_file() {
            return Some(root);
        }
    }
    let mut dir = pkg.canonicalize().ok()?;
    loop {
        if dir.join("src/wasm/wasm_abi.h").is_file() {
            return Some(dir);
        }
        if !dir.pop() {
            return None;
        }
    }
}

fn copy_file(src: &Path, dst: &Path) {
    if let Some(parent) = dst.parent() {
        let _ = fs::create_dir_all(parent);
    }
    if let Err(e) = fs::copy(src, dst) {
        eprintln!("error: copying {} -> {}: {e}", src.display(), dst.display());
    }
}

fn copy_dir(src: &Path, dst: &Path) -> std::io::Result<()> {
    fs::create_dir_all(dst)?;
    for entry in fs::read_dir(src)? {
        let entry = entry?;
        let from = entry.path();
        let to = dst.join(entry.file_name());
        if from.is_dir() {
            copy_dir(&from, &to)?;
        } else if entry.file_name() != ".gitkeep" {
            fs::copy(&from, &to)?;
        }
    }
    Ok(())
}

fn dir_stats(dir: &Path) -> (usize, u64) {
    let mut files = 0;
    let mut bytes = 0;
    fn walk(dir: &Path, files: &mut usize, bytes: &mut u64) {
        for entry in fs::read_dir(dir).into_iter().flatten().flatten() {
            let p = entry.path();
            if p.is_dir() {
                walk(&p, files, bytes);
            } else if let Ok(md) = entry.metadata() {
                *files += 1;
                *bytes += md.len();
            }
        }
    }
    walk(dir, &mut files, &mut bytes);
    (files, bytes)
}

fn human_bytes(n: u64) -> String {
    if n < 1024 {
        format!("{n} B")
    } else if n < 1024 * 1024 {
        format!("{:.1} KiB", n as f64 / 1024.0)
    } else {
        format!("{:.1} MiB", n as f64 / (1024.0 * 1024.0))
    }
}
