//! Talking to greetd, the daemon that logs people in (greetd-ipc(7)): a thread that owns the
//! connection, so a slow PAM (a wrong password takes seconds) never stalls the login screen.
//!
//! One message is a u32 length in native byte order, then that many bytes of JSON.

use std::io::{Read, Write};
use std::os::unix::net::UnixStream;
use std::sync::mpsc::{Receiver, Sender};

use serde_json::{json, Value};
use smithay_client_toolkit::reexports::calloop::channel;

/// What the login screen asks for.
pub enum Ask {
    /// Log `user` in. The password answers PAM's first secret question; without one it's asked for.
    Begin { user: String, password: Option<String> },
    /// The answer to `Event::Prompt`.
    Answer(String),
    /// Never mind (another user was chosen while PAM waits for an answer).
    Cancel,
    /// After `Event::Ready`: run this once the login screen is gone.
    Launch { cmd: Vec<String>, env: Vec<String> },
}

pub enum Event {
    /// PAM wants something typed (`secret`: not to be shown).
    Prompt { text: String, secret: bool },
    /// PAM has something to say ("Place your finger on the reader").
    Info(String),
    /// Wrong password, or anything else: start over.
    Failed(String),
    /// Logged in; send `Launch`.
    Ready,
    /// The session starts when this process ends.
    Launched,
}

const MAX_MESSAGE: usize = 1 << 20;

fn send(stream: &mut (impl Read + Write), msg: &Value) -> std::io::Result<Value> {
    let mut body = serde_json::to_vec(msg)?;
    let len = (body.len() as u32).to_ne_bytes();
    let sent = stream.write_all(&len).and_then(|()| stream.write_all(&body)).and_then(|()| stream.flush());
    body.fill(0); // it may hold a password
    sent?;
    let mut len = [0; 4];
    stream.read_exact(&mut len)?;
    let len = u32::from_ne_bytes(len) as usize;
    if len > MAX_MESSAGE {
        return Err(std::io::Error::other("greetd's answer is too long"));
    }
    let mut body = vec![0; len];
    stream.read_exact(&mut body)?;
    Ok(serde_json::from_slice(&body)?)
}

pub fn wipe(s: &mut String) {
    // SAFETY: zero bytes are valid UTF-8.
    unsafe { s.as_bytes_mut().fill(0) };
    s.clear();
}

/// Runs until the login screen goes away.
pub fn run(mut stream: UnixStream, asks: Receiver<Ask>, events: channel::Sender<Event>) {
    let mut next = None;
    loop {
        let Some(ask) = next.take().or_else(|| asks.recv().ok()) else { return };
        let res = match ask {
            Ask::Begin { user, password } => log_in(&mut stream, &asks, &events, &user, password, &mut next),
            Ask::Launch { cmd, env } => {
                send(&mut stream, &json!({"type": "start_session", "cmd": cmd, "env": env})).map(|r| {
                    Some(match r["type"].as_str() {
                        Some("success") => Event::Launched,
                        _ => failed(&mut stream, &r),
                    })
                })
            }
            Ask::Answer(mut a) => {
                wipe(&mut a);
                Ok(None) // nothing asked
            }
            Ask::Cancel => Ok(None),
        };
        let event = match res {
            Ok(None) => continue,
            Ok(Some(e)) => e,
            Err(err) => Event::Failed(format!("greetd: {err}")),
        };
        if events.send(event).is_err() {
            return;
        }
    }
}

fn failed(stream: &mut UnixStream, r: &Value) -> Event {
    let _ = send(stream, &json!({"type": "cancel_session"}));
    let wrong = r["error_type"] == "auth_error";
    let text = r["description"].as_str().unwrap_or("unknown error");
    Event::Failed(if wrong { String::new() } else { text.to_owned() })
}

/// One go at logging in, until PAM says yes or no. `Ok(None)` = given up (see `next`).
fn log_in(
    stream: &mut UnixStream,
    asks: &Receiver<Ask>,
    events: &channel::Sender<Event>,
    user: &str,
    mut password: Option<String>,
    next: &mut Option<Ask>,
) -> std::io::Result<Option<Event>> {
    let mut r = send(stream, &json!({"type": "create_session", "username": user}))?;
    loop {
        match r["type"].as_str() {
            Some("success") => return Ok(Some(Event::Ready)),
            Some("auth_message") => {
                let text = r["auth_message"].as_str().unwrap_or_default().trim().to_owned();
                let secret = match r["auth_message_type"].as_str() {
                    Some("secret") => true,
                    Some("visible") => false,
                    _ => {
                        let _ = events.send(Event::Info(text));
                        r = send(stream, &json!({"type": "post_auth_message_response"}))?;
                        continue;
                    }
                };
                let mut answer = match password.take_if(|_| secret) {
                    Some(p) => p,
                    None => {
                        let _ = events.send(Event::Prompt { text, secret });
                        match asks.recv() {
                            Ok(Ask::Answer(a)) => a,
                            other => {
                                let _ = send(stream, &json!({"type": "cancel_session"}));
                                *next = other.ok();
                                return Ok(None);
                            }
                        }
                    }
                };
                let msg = json!({"type": "post_auth_message_response", "response": answer});
                wipe(&mut answer);
                let res = send(stream, &msg);
                if let Value::Object(mut m) = msg {
                    if let Some(Value::String(s)) = m.get_mut("response") {
                        wipe(s);
                    }
                }
                r = res?;
            }
            _ => return Ok(Some(failed(stream, &r))),
        }
    }
}

/// Connects to greetd, if this is a greeter.
pub fn start(events: channel::Sender<Event>) -> anyhow::Result<Sender<Ask>> {
    let path = std::env::var_os("GREETD_SOCK")
        .ok_or_else(|| anyhow::anyhow!("GREETD_SOCK is not set: the login screen is started by greetd"))?;
    let stream = UnixStream::connect(path)?;
    let (tx, rx) = std::sync::mpsc::channel();
    std::thread::Builder::new().name("greetd".into()).spawn(move || run(stream, rx, events))?;
    Ok(tx)
}
