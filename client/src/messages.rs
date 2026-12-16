//! The messages of the protocol, as JSON.
//!
//! Unknown fields are ignored on both sides.

use base64::Engine as _;
use base64::engine::general_purpose::STANDARD;
use serde::{Deserialize, Deserializer, Serialize, Serializer};
use serde_json::{Map, Value, json};

use crate::wire::WireError;

/// The first message of the box after the handshake.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(tag = "type", rename = "hello")]
pub struct Hello {
    pub protocol: u8,
    #[serde(rename = "box")]
    pub box_info: BoxInfo,
    pub limits: Limits,
    /// Empty when the box sends none.
    #[serde(default)]
    pub kems: Vec<String>,
    pub driver: DriverInfo,
    pub machine: MachineInfo,
    pub state: StateMsg,
}

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct BoxInfo {
    pub id: String,
    pub name: String,
    pub firmware: String,
    pub board: String,
}

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct Limits {
    pub slots: u32,
    pub slot_bytes: u64,
    pub chunk_max_bytes: u64,
}

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct DriverInfo {
    pub name: String,
    pub framing: String,
}

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct MachineInfo {
    pub connected: bool,
    pub vendor: Option<u16>,
    pub product: Option<u16>,
    pub name: Option<String>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum State {
    NoMachine,
    Idle,
    Loaded,
    Running,
    Stalled,
    Paused,
    Sent,
    Done,
    Failed,
    Stopped,
    /// A state a newer box sends.
    #[serde(other)]
    Unknown,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct Holder {
    pub job_id: String,
    pub job_name: String,
    pub holder_name: String,
}

/// What the person should do next.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct Wait {
    pub wait_id: Option<String>,
    pub job: String,
    pub step: String,
    pub actions: Vec<String>,
}

/// The state of the box. The answer to a `state` request is an ok with this in `state`.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(tag = "type", rename = "state")]
pub struct StateMsg {
    pub state: State,
    pub run_id: Option<String>,
    pub run_name: Option<String>,
    pub bytes_total: u64,
    pub bytes_sent: u64,
    pub chunks_total: u32,
    pub chunk_next: Option<u32>,
    pub reason: Option<String>,
    pub holder: Option<Holder>,
    pub waiting: Option<Wait>,
}

/// A button press or a Home Assistant action. Sent only to the holder.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(tag = "type", rename = "event")]
pub struct Event {
    pub source: String,
    pub action: String,
    pub wait_id: String,
}

/// The box finished a pairing.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(tag = "type", rename = "paired")]
pub struct Paired {
    #[serde(with = "hex16")]
    pub key_id: [u8; 16],
    #[serde(with = "b64_32")]
    pub box_random: [u8; 32],
    #[serde(with = "b64_vec")]
    pub ct: Vec<u8>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum PairFailReason {
    Timeout,
    Full,
    Closed,
    /// A reason a newer box sends.
    #[serde(other)]
    Unknown,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum ErrorCode {
    BadRequest,
    UnknownType,
    State,
    Busy,
    NotHolder,
    ChunkCheck,
    RunCheck,
    Kind,
    UnknownRun,
    Update,
    Kem,
    /// A code a newer box sends.
    #[serde(other)]
    Unknown,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum UpdateAction {
    Check,
    Install,
}

/// A message from the app. The `req` is added by [`Request::to_json`].
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(tag = "type", rename_all = "snake_case")]
pub enum Request {
    State,
    Pair {
        app_name: String,
        kem: String,
        #[serde(with = "b64_vec")]
        ek: Vec<u8>,
    },
    Unpair,
    Hold {
        job_id: String,
        job_name: String,
        holder_id: String,
        holder_name: String,
        /// Take the box from a holder that was away long enough. Left out of
        /// the JSON when false.
        #[serde(default, skip_serializing_if = "is_false")]
        take_over: bool,
    },
    Release {
        job_id: String,
        holder_id: String,
    },
    Upload {
        run_id: String,
        name: String,
        kind: String,
        size: u64,
        sha256: String,
        chunks: u32,
    },
    Chunk {
        run_id: String,
        index: u32,
        size: u64,
        packed_size: u64,
        sha256: String,
    },
    Start {
        run_id: String,
    },
    Pause {
        run_id: String,
    },
    Resume {
        run_id: String,
    },
    Stop {
        run_id: String,
    },
    /// The person reset the plotter with its own button after a failed or
    /// stopped run.
    ResetDone {
        run_id: String,
    },
    /// The person says the plotter stopped moving after a sent run.
    MachineStopped {
        run_id: String,
    },
    Waiting {
        wait_id: Option<String>,
        job: String,
        step: String,
        actions: Vec<String>,
    },
    Update {
        action: UpdateAction,
    },
}

impl Request {
    /// The JSON object of this request with its `req` number.
    pub fn to_json(&self, req: u32) -> Value {
        let mut v = serde_json::to_value(self).expect("a request serializes");
        v.as_object_mut()
            .expect("a request is an object")
            .insert("req".into(), req.into());
        v
    }
}

/// A message from the box.
// Hello is large but sent once per connection, so boxing it buys nothing.
#[allow(clippy::large_enum_variant)]
#[derive(Debug, Clone, PartialEq)]
pub enum BoxMsg {
    Ok {
        req: u32,
        extra: Map<String, Value>,
    },
    /// `holder` and `away_s` come with `busy`: who holds the box, and for
    /// how many seconds the holder has had no connection that holds it (null
    /// while it has one).
    Error {
        req: u32,
        code: ErrorCode,
        message: String,
        holder: Option<Holder>,
        away_s: Option<u64>,
    },
    Hello(Hello),
    State(StateMsg),
    Want {
        run_id: String,
        index: u32,
    },
    Event(Event),
    PairWait,
    Paired(Paired),
    PairFailed {
        reason: PairFailReason,
    },
}

fn bad(e: impl std::fmt::Display) -> WireError {
    WireError::Message(e.to_string())
}

fn field<T: serde::de::DeserializeOwned>(
    obj: &Map<String, Value>,
    name: &str,
) -> Result<T, WireError> {
    let v = obj
        .get(name)
        .ok_or_else(|| bad(format!("The field {name} is missing.")))?;
    serde_json::from_value(v.clone())
        .map_err(|e| bad(format!("The field {name} is not valid: {e}")))
}

impl BoxMsg {
    /// Parse a message. Unknown fields are ignored.
    pub fn from_json(value: Value) -> Result<Self, WireError> {
        let Value::Object(mut obj) = value else {
            return Err(bad("The message is not a JSON object."));
        };
        let kind: String = field(&obj, "type")?;
        let whole = |obj: Map<String, Value>| Value::Object(obj);
        Ok(match kind.as_str() {
            "ok" => {
                let req = field(&obj, "req")?;
                obj.remove("type");
                obj.remove("req");
                Self::Ok { req, extra: obj }
            }
            "error" => Self::Error {
                req: field(&obj, "req")?,
                code: field(&obj, "code")?,
                message: field(&obj, "message")?,
                holder: match obj.get("holder") {
                    None | Some(Value::Null) => None,
                    Some(_) => Some(field(&obj, "holder")?),
                },
                away_s: match obj.get("away_s") {
                    None | Some(Value::Null) => None,
                    Some(_) => Some(field(&obj, "away_s")?),
                },
            },
            "hello" => Self::Hello(serde_json::from_value(whole(obj)).map_err(bad)?),
            "state" => Self::State(serde_json::from_value(whole(obj)).map_err(bad)?),
            "want" => Self::Want {
                run_id: field(&obj, "run_id")?,
                index: field(&obj, "index")?,
            },
            "event" => Self::Event(serde_json::from_value(whole(obj)).map_err(bad)?),
            "pair_wait" => Self::PairWait,
            "paired" => Self::Paired(serde_json::from_value(whole(obj)).map_err(bad)?),
            "pair_failed" => Self::PairFailed {
                reason: field(&obj, "reason")?,
            },
            other => return Err(bad(format!("The message type {other} is not known."))),
        })
    }

    /// For an ok answer to `state`: the state object in `extra`.
    pub fn answer_state(&self) -> Option<Result<StateMsg, WireError>> {
        let Self::Ok { extra, .. } = self else {
            return None;
        };
        let v = extra.get("state")?;
        Some(serde_json::from_value(v.clone()).map_err(bad))
    }

    /// The JSON object of this message.
    pub fn to_json(&self) -> Value {
        match self {
            Self::Ok { req, extra } => {
                let mut o = extra.clone();
                o.insert("type".into(), "ok".into());
                o.insert("req".into(), (*req).into());
                Value::Object(o)
            }
            Self::Error {
                req,
                code,
                message,
                holder,
                away_s,
            } => {
                let mut v = json!({"type": "error", "req": req, "code": code, "message": message});
                // busy has both; away_s is null while the holder is connected.
                if holder.is_some() || away_s.is_some() {
                    v["holder"] = serde_json::to_value(holder).expect("serializes");
                    v["away_s"] = serde_json::to_value(away_s).expect("serializes");
                }
                v
            }
            Self::Hello(m) => serde_json::to_value(m).expect("serializes"),
            Self::State(m) => serde_json::to_value(m).expect("serializes"),
            Self::Want { run_id, index } => {
                json!({"type": "want", "run_id": run_id, "index": index})
            }
            Self::Event(m) => serde_json::to_value(m).expect("serializes"),
            Self::PairWait => json!({"type": "pair_wait"}),
            Self::Paired(m) => serde_json::to_value(m).expect("serializes"),
            Self::PairFailed { reason } => json!({"type": "pair_failed", "reason": reason}),
        }
    }
}

fn is_false(b: &bool) -> bool {
    !*b
}

mod b64_vec {
    use super::*;

    pub fn serialize<S: Serializer>(v: &[u8], s: S) -> Result<S::Ok, S::Error> {
        s.serialize_str(&STANDARD.encode(v))
    }

    pub fn deserialize<'de, D: Deserializer<'de>>(d: D) -> Result<Vec<u8>, D::Error> {
        let text = String::deserialize(d)?;
        STANDARD.decode(text).map_err(serde::de::Error::custom)
    }
}

mod b64_32 {
    use super::*;

    pub fn serialize<S: Serializer>(v: &[u8; 32], s: S) -> Result<S::Ok, S::Error> {
        b64_vec::serialize(v, s)
    }

    pub fn deserialize<'de, D: Deserializer<'de>>(d: D) -> Result<[u8; 32], D::Error> {
        let bytes = b64_vec::deserialize(d)?;
        <[u8; 32]>::try_from(bytes.as_slice())
            .map_err(|_| serde::de::Error::custom("expected 32 bytes"))
    }
}

mod hex16 {
    use super::*;

    pub fn serialize<S: Serializer>(v: &[u8; 16], s: S) -> Result<S::Ok, S::Error> {
        let text: String = v.iter().map(|b| format!("{b:02x}")).collect();
        s.serialize_str(&text)
    }

    pub fn deserialize<'de, D: Deserializer<'de>>(d: D) -> Result<[u8; 16], D::Error> {
        let text = String::deserialize(d)?;
        if text.len() != 32 || !text.is_ascii() {
            return Err(serde::de::Error::custom("expected 32 hex characters"));
        }
        let mut out = [0u8; 16];
        for (i, byte) in out.iter_mut().enumerate() {
            *byte = u8::from_str_radix(&text[2 * i..2 * i + 2], 16)
                .map_err(serde::de::Error::custom)?;
        }
        Ok(out)
    }
}
