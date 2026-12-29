use std::collections::HashSet;
use std::fs;
use std::path::Path;
use std::process::ExitCode;

#[derive(Default)]
pub struct Report {
    pub errors: Vec<String>,
    pub warnings: Vec<String>,
}

impl Report {
    fn error(&mut self, msg: String) {
        self.errors.push(msg);
    }
    fn warn(&mut self, msg: String) {
        self.warnings.push(msg);
    }
}

pub fn run(args: &[String]) -> ExitCode {
    let dir = match args.first() {
        Some(d) if !d.starts_with("--") => d.as_str(),
        _ => ".",
    };
    let report = validate(Path::new(dir));
    for e in &report.errors {
        eprintln!("error: {e}");
    }
    for w in &report.warnings {
        println!("warning: {w}");
    }
    if report.errors.is_empty() {
        println!("ok: {} is a valid Skolla package", dir);
        ExitCode::SUCCESS
    } else {
        eprintln!("{} error(s)", report.errors.len());
        ExitCode::from(1)
    }
}

const KEYWORDS: [&str; 12] = [
    "gravity",
    "physics_limits",
    "asset",
    "wasm_system",
    "wasm_graph",
    "skeleton",
    "animation",
    "ui_viewport",
    "ui_document",
    "camera",
    "wave_grid",
    "entity",
];

pub fn validate(pkg: &Path) -> Report {
    let mut r = Report::default();

    let scene_path = pkg.join("skolla_scene.txt");
    let text = match fs::read_to_string(&scene_path) {
        Ok(t) => t,
        Err(_) => {
            r.error(format!("missing skolla_scene.txt in {}", pkg.display()));
            return r;
        }
    };

    let pkg_json = pkg.join("skolla_package.json");
    if !pkg_json.exists() {
        r.warn("skolla_package.json missing (required to serve or publish as a package)".into());
    } else {
        match fs::read_to_string(&pkg_json) {
            Ok(json) => {
                for field in ["package_id", "title", "version", "entry_scene"] {
                    if !json.contains(&format!("\"{field}\"")) {
                        r.error(format!("skolla_package.json: missing required field `{field}`"));
                    }
                }
                let entry = extract_json_string(&json, "entry_scene")
                    .unwrap_or_else(|| "skolla_scene.txt".to_string());
                if !pkg.join(&entry).is_file() {
                    r.error(format!("entry_scene `{entry}` does not exist"));
                }
            }
            Err(e) => r.error(format!("cannot read skolla_package.json: {e}")),
        }
    }

    let mut asset_ids: HashSet<String> = HashSet::new();
    let mut skeleton_names: HashSet<String> = HashSet::new();
    let mut anim_names: HashSet<String> = HashSet::new();

    for (lineno, raw) in text.lines().enumerate() {
        let line_no_comment = raw.split('#').next().unwrap_or("");
        let line = line_no_comment.trim();
        if line.is_empty() {
            continue;
        }
        let toks: Vec<&str> = line.split_whitespace().collect();
        let (lineno, kw) = (lineno + 1, toks[0]);
        let at = || format!("skolla_scene.txt:{lineno}: {kw}");

        if !KEYWORDS.contains(&kw) {
            r.error(format!("{}: unknown directive", at()));
            continue;
        }

        match kw {
            "gravity" => {
                if toks.len() != 4 || toks[1..].iter().any(|t| t.parse::<f32>().is_err()) {
                    r.error(format!("{}: expected `gravity <x> <y> <z>`", at()));
                }
            }
            "physics_limits" => {
                if toks.len() != 4 || toks[1..].iter().any(|t| t.parse::<u32>().is_err()) {
                    r.error(format!("{}: expected `physics_limits <bodies> <pairs> <contacts>`", at()));
                }
            }
            "asset" => {
                if toks.len() < 3 {
                    r.error(format!("{}: expected `asset <id> <name>`", at()));
                    continue;
                }
                if !asset_ids.insert(toks[1].to_string()) {
                    r.warn(format!("{}: asset id {} declared twice", at(), toks[1]));
                }
                if !pkg.join(toks[2]).is_file() {
                    r.error(format!("{}: asset file `{}` not found", at(), toks[2]));
                }
            }
            "wasm_system" => {
                if toks.len() < 2 {
                    r.error(format!("{}: expected `wasm_system <path> [name <n>] ...`", at()));
                    continue;
                }
                if !pkg.join(toks[1]).is_file() {
                    r.error(format!(
                        "{}: module `{}` not found (run `skolla build-dir` to compile it)",
                        at(),
                        toks[1]
                    ));
                }
            }
            "wasm_graph" => {
                if toks.len() < 2 || !pkg.join(toks[1]).is_file() {
                    r.error(format!("{}: graph file `{}` not found", at(), toks.get(1).copied().unwrap_or("")));
                }
            }
            "skeleton" => {
                if toks.len() < 3 {
                    r.error(format!("{}: expected `skeleton <name> <path> [bones]`", at()));
                    continue;
                }
                skeleton_names.insert(toks[1].to_string());
                if !pkg.join(toks[2]).is_file() {
                    r.error(format!("{}: skeleton file `{}` not found", at(), toks[2]));
                }
                if let Some(bones) = toks.get(3) {
                    if !pkg.join(bones).is_file() {
                        r.error(format!("{}: bones file `{}` not found", at(), bones));
                    }
                }
            }
            "animation" => {
                if toks.len() < 3 {
                    r.error(format!("{}: expected `animation <name> <path>`", at()));
                    continue;
                }
                anim_names.insert(toks[1].to_string());
                if !pkg.join(toks[2]).is_file() {
                    r.error(format!("{}: animation file `{}` not found", at(), toks[2]));
                }
            }
            "ui_viewport" => {
                if !(3..=5).contains(&toks.len())
                    || toks[1..].iter().any(|t| t.parse::<f32>().is_err())
                {
                    r.error(format!("{}: expected `ui_viewport <w> <h> [dp_ratio]`", at()));
                }
            }
            "ui_document" => {
                if toks.len() < 2 {
                    r.error(format!("{}: expected `ui_document <path> [hidden]`", at()));
                    continue;
                }
                if !pkg.join(toks[1]).is_file() {
                    r.error(format!("{}: UI document `{}` not found", at(), toks[1]));
                }
            }
            "camera" => {
                if toks.len() < 9
                    || toks[1] != "pos"
                    || toks[5] != "look"
                    || toks[2..5].iter().chain(&toks[6..9]).any(|t| t.parse::<f32>().is_err())
                {
                    r.error(format!(
                        "{}: expected `camera pos <x y z> look <tx ty tz> [fov f] [near n] [far f]`",
                        at()
                    ));
                } else {
                    let mut j = 9;
                    while j + 1 < toks.len() {
                        let key = toks[j];
                        if !matches!(key, "fov" | "near" | "far") {
                            r.error(format!("{}: unknown camera option `{key}`", at()));
                            break;
                        }
                        match toks.get(j + 1).map(|v| v.parse::<f32>()) {
                            Some(Ok(_)) => j += 2,
                            _ => {
                                r.error(format!("{}: option `{key}` needs a float", at()));
                                break;
                            }
                        }
                    }
                }
            }
            "wave_grid" => {
                if toks.len() != 6 || toks[1..5].iter().any(|t| t.parse::<u32>().is_err()) {
                    r.error(format!("{}: expected `wave_grid <nx> <ny> <spacing> <id>`", at()));
                }
            }
            "entity" => {
                let mut j = 1;
                while j < toks.len() {
                    match toks[j] {
                        "asset" => {
                            if let Some(id) = toks.get(j + 1) {
                                if !asset_ids.contains(*id) {
                                    r.warn(format!("{}: references undeclared asset id {id}", at()));
                                }
                                j += 2;
                            } else {
                                break;
                            }
                        }
                        "skeleton" => {
                            if let Some(n) = toks.get(j + 1) {
                                if !skeleton_names.contains(*n) {
                                    r.warn(format!("{}: references undeclared skeleton `{n}`", at()));
                                }
                                j += 2;
                            } else {
                                break;
                            }
                        }
                        "anim" => {
                            if let Some(n) = toks.get(j + 1) {
                                if !anim_names.contains(*n) {
                                    r.warn(format!("{}: references undeclared animation `{n}`", at()));
                                }
                                j += 2;
                            } else {
                                break;
                            }
                        }
                        _ => j += 1,
                    }
                }
            }
            _ => {}
        }
    }

    r
}

fn extract_json_string(json: &str, key: &str) -> Option<String> {
    let marker = format!("\"{key}\"");
    let start = json.find(&marker)? + marker.len();
    let rest = &json[start..];
    let colon = rest.find(':')?;
    let rest = rest[colon + 1..].trim_start();
    let rest = rest.strip_prefix('"')?;
    let end = rest.find('"')?;
    Some(rest[..end].to_string())
}
