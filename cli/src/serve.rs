use std::io::{BufRead, BufReader, Write};
use std::net::{TcpListener, TcpStream};
use std::path::{Path, PathBuf};
use std::process::ExitCode;

pub fn run(args: &[String]) -> ExitCode {
    let mut dir = PathBuf::from(".");
    let mut port: u16 = 8642;
    let mut host = "127.0.0.1".to_string();
    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--port" => match args.get(i + 1).and_then(|v| v.parse().ok()) {
                Some(p) => {
                    port = p;
                    i += 2;
                }
                None => {
                    eprintln!("error: --port requires a number");
                    return ExitCode::from(2);
                }
            },
            "--host" => match args.get(i + 1) {
                Some(h) => {
                    host = h.clone();
                    i += 2;
                }
                None => {
                    eprintln!("error: --host requires a value");
                    return ExitCode::from(2);
                }
            },
            s if !s.starts_with("--") => {
                dir = PathBuf::from(s);
                i += 1;
            }
            other => {
                eprintln!("error: unexpected argument `{other}`");
                return ExitCode::from(2);
            }
        }
    }

    if !dir.is_dir() {
        eprintln!("error: `{}` is not a directory", dir.display());
        return ExitCode::from(1);
    }

    let root = dir.canonicalize().unwrap_or(dir);
    let listener = match TcpListener::bind((host.as_str(), port)) {
        Ok(l) => l,
        Err(e) => {
            eprintln!("error: cannot bind {host}:{port}: {e}");
            return ExitCode::from(1);
        }
    };

    println!("skolla serve: http://{host}:{port}/  (root: {})", root.display());
    println!("press Ctrl-C to stop");

    for stream in listener.incoming() {
        match stream {
            Ok(s) => {
                let root = root.clone();
                std::thread::spawn(move || handle(s, root));
            }
            Err(e) => eprintln!("warning: connection error: {e}"),
        }
    }
    ExitCode::SUCCESS
}

fn handle(stream: TcpStream, root: PathBuf) {
    let mut reader = BufReader::new(match stream.try_clone() {
        Ok(s) => s,
        Err(_) => return,
    });
    let mut request_line = String::new();
    if reader.read_line(&mut request_line).is_err() {
        return;
    }
    let mut parts = request_line.split_whitespace();
    let method = parts.next().unwrap_or("").to_string();
    let target = parts.next().unwrap_or("/").to_string();

    let head_only = method == "HEAD";
    let body_only = matches!(method.as_str(), "GET" | "HEAD");
    if !body_only {
        respond(&stream, 405, "Method Not Allowed", b"text/plain; charset=utf-8", b"method not allowed\n", false);
        return;
    }

    let raw_path = target.split('?').next().unwrap_or("/");
    let decoded = percent_decode(raw_path);
    let Some(rel) = sanitize_path(&decoded) else {
        respond(&stream, 400, "Bad Request", b"text/plain; charset=utf-8", b"bad request\n", false);
        return;
    };
    let full = root.join(&rel);

    if full.is_dir() {
        let html = listing_html(&root, &full, &rel);
        respond(&stream, 200, "OK", b"text/html; charset=utf-8", html.as_bytes(), head_only);
    } else if full.is_file() {
        match std::fs::read(&full) {
            Ok(data) => respond(&stream, 200, "OK", content_type(&full).as_bytes(), &data, head_only),
            Err(_) => respond(&stream, 500, "Internal Server Error", b"text/plain; charset=utf-8", b"read error\n", false),
        }
    } else {
        respond(&stream, 404, "Not Found", b"text/plain; charset=utf-8", b"not found\n", head_only);
    }
}

fn respond(mut stream: &TcpStream, code: u16, reason: &str, ctype: &[u8], body: &[u8], head_only: bool) {
    let mut response = Vec::new();
    let _ = write!(
        response,
        "HTTP/1.1 {code} {reason}\r\nContent-Type: "
    );
    response.extend_from_slice(ctype);
    let _ = write!(
        response,
        "\r\nContent-Length: {}\r\nAccess-Control-Allow-Origin: *\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
        body.len()
    );
    if !head_only {
        response.extend_from_slice(body);
    }
    let _ = stream.write_all(&response);
    let _ = stream.flush();
}

fn sanitize_path(path: &str) -> Option<PathBuf> {
    if path.contains('\0') {
        return None;
    }
    let mut out = PathBuf::new();
    for seg in path.split('/') {
        if seg.is_empty() || seg == "." {
            continue;
        }
        if seg == ".." {
            return None;
        }
        out.push(seg);
    }
    Some(out)
}

fn percent_decode(s: &str) -> String {
    let bytes = s.as_bytes();
    let mut out = Vec::with_capacity(bytes.len());
    let mut i = 0;
    while i < bytes.len() {
        match bytes[i] {
            b'%' if i + 2 < bytes.len() => {
                let hex = std::str::from_utf8(&bytes[i + 1..i + 3]).ok();
                match hex.and_then(|h| u8::from_str_radix(h, 16).ok()) {
                    Some(b) => {
                        out.push(b);
                        i += 3;
                    }
                    None => {
                        out.push(bytes[i]);
                        i += 1;
                    }
                }
            }
            b => {
                out.push(b);
                i += 1;
            }
        }
    }
    String::from_utf8_lossy(&out).into_owned()
}

fn listing_html(root: &Path, dir: &Path, rel: &Path) -> String {
    let title = std::fs::read_to_string(root.join("skolla_package.json"))
        .ok()
        .and_then(|j| {
            let m = "\"title\"";
            let start = j.find(m)? + m.len();
            let rest = &j[start..];
            let colon = rest.find(':')?;
            let rest = rest[colon + 1..].trim_start().strip_prefix('"')?;
            Some(rest[..rest.find('"')?].to_string())
        });

    let mut html = String::new();
    html.push_str("<!DOCTYPE html><html><head><skolla charset=\"utf-8\"><title>");
    html.push_str(&escape(title.as_deref().unwrap_or("skolla serve")));
    html.push_str("</title></head><body><h1>");
    html.push_str(&escape(title.as_deref().unwrap_or("Index")));
    html.push_str("</h1><h2>/");
    html.push_str(&escape(&rel.to_string_lossy()));
    html.push_str("</h2><ul>");
    if !rel.as_os_str().is_empty() {
        html.push_str("<li><a href=\"../\">../</a></li>");
    }
    let mut entries: Vec<_> = std::fs::read_dir(dir).into_iter().flatten().flatten().collect();
    entries.sort_by_key(|e| e.file_name());
    for entry in entries {
        let name = entry.file_name().to_string_lossy().into_owned();
        if name.starts_with('.') {
            continue;
        }
        let p = entry.path();
        let href = if p.is_dir() { format!("{name}/") } else { name.clone() };
        html.push_str("<li><a href=\"");
        html.push_str(&escape(&href));
        html.push_str("\">");
        html.push_str(&escape(&href));
        html.push_str("</a></li>");
    }
    html.push_str("</ul><hr><small>served by skolla-cli</small></body></html>");
    html
}

fn escape(s: &str) -> String {
    s.replace('&', "&amp;")
        .replace('<', "&lt;")
        .replace('>', "&gt;")
        .replace('"', "&quot;")
}

fn content_type(path: &Path) -> &'static str {
    match path.extension().and_then(|e| e.to_str()).unwrap_or("") {
        "wasm" => "application/wasm",
        "aot" => "application/octet-stream",
        "rml" | "rcss" | "txt" | "py" => "text/plain; charset=utf-8",
        "glb" => "model/gltf-binary",
        "gltf" => "model/gltf+json",
        "json" => "application/json",
        "html" | "htm" => "text/html; charset=utf-8",
        "css" => "text/css",
        "png" => "image/png",
        "jpg" | "jpeg" => "image/jpeg",
        "webp" => "image/webp",
        "svg" => "image/svg+xml",
        "wav" => "audio/wav",
        "mp3" => "audio/mpeg",
        "ogg" => "audio/ogg",
        "ozz" | "bin" => "application/octet-stream",
        _ => "application/octet-stream",
    }
}
