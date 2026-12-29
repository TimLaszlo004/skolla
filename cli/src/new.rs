use crate::templates;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::ExitCode;

pub fn run(args: &[String]) -> ExitCode {
    let mut name: Option<&str> = None;
    let mut lang = "rust".to_string();
    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--lang" => {
                lang = match args.get(i + 1) {
                    Some(l) => l.clone(),
                    None => {
                        eprintln!("error: --lang requires a value (rust|python|c)");
                        return ExitCode::from(2);
                    }
                };
                i += 2;
            }
            s if !s.starts_with("--") && name.is_none() => {
                name = Some(s);
                i += 1;
            }
            other => {
                eprintln!("error: unexpected argument `{other}`");
                return ExitCode::from(2);
            }
        }
    }

    let name = match name {
        Some(n) => n,
        None => {
            eprintln!("error: `skolla new` requires a package name\n\nusage: skolla new <name> [--lang rust|python|c]");
            return ExitCode::from(2);
        }
    };

    if !matches!(lang.as_str(), "rust" | "python" | "c") {
        eprintln!("error: unknown lang `{lang}` (expected rust, python or c)");
        return ExitCode::from(2);
    }

    let dir = Path::new(name);
    if dir.exists() {
        eprintln!("error: `{name}` already exists");
        return ExitCode::from(1);
    }
    let Some(base) = dir.file_name().and_then(|s| s.to_str()).filter(|s| !s.is_empty()) else {
        eprintln!("error: invalid package name `{name}`");
        return ExitCode::from(2);
    };

    let title = base.replace(['-', '_'], " ");
    let title = title
        .split_whitespace()
        .next()
        .map(|w| w.to_string())
        .map(|w| {
            let mut c = w.chars();
            match c.next() {
                Some(f) => f.to_uppercase().collect::<String>() + c.as_str(),
                None => w,
            }
        })
        .unwrap_or_else(|| "MyGame".to_string());
    let package_id = format!("dev.local.{}", base.to_lowercase().replace(['-', ' ', '_'], ""));

    let apply = |tpl: &str| -> String {
        tpl.replace("{{TITLE}}", &title).replace("{{PACKAGE_ID}}", &package_id)
    };

    let src_name = match lang.as_str() {
        "python" => "game.py",
        "c" => "game.c",
        _ => "game.rs",
    };
    let src_tpl = match lang.as_str() {
        "python" => templates::GAME_PY,
        "c" => templates::GAME_C,
        _ => templates::GAME_RS,
    };

    let steps: Vec<(PathBuf, String)> = vec![
        (dir.join("skolla_package.json"), apply(templates::PACKAGE_JSON)),
        (dir.join("skolla_scene.txt"), apply(templates::SCENE_MANIFEST)),
        (dir.join("ui/main.rml"), apply(templates::MAIN_RML)),
        (dir.join("README.md"), apply(templates::PACKAGE_README)),
        (dir.join(".gitignore"), "/build/\n".to_string()),
        (dir.join("src").join(src_name), apply(src_tpl)),
    ];

    for sub in ["src", "ui", "assets", "audio"] {
        if let Err(e) = fs::create_dir_all(dir.join(sub)) {
            eprintln!("error: cannot create {}: {e}", dir.join(sub).display());
            return ExitCode::from(1);
        }
    }
    for (path, content) in &steps {
        if let Err(e) = fs::write(path, content) {
            eprintln!("error: cannot write {}: {e}", path.display());
            return ExitCode::from(1);
        }
    }
    fs::write(dir.join("assets/.gitkeep"), b"").ok();
    fs::write(dir.join("audio/.gitkeep"), b"").ok();

    println!("created package `{name}` ({lang} gameplay system)");
    println!("\nnext steps:");
    println!("  cd {name}");
    println!("  skolla build-dir");
    println!("  skolla validate");
    println!("  skolla serve build");
    ExitCode::SUCCESS
}
