use serde_json::{Number, Value};
use thiserror::Error;

#[derive(Clone, Copy, Debug, Eq, Hash, Ord, PartialEq, PartialOrd)]
#[repr(u32)]
pub enum PayloadKind {
    None = 0,
    Int32 = 1,
    Float64 = 2,
}

impl PayloadKind {
    #[must_use]
    pub const fn label(self) -> &'static str {
        match self {
            Self::None => "none",
            Self::Int32 => "int32",
            Self::Float64 => "float64",
        }
    }
}

impl TryFrom<u32> for PayloadKind {
    type Error = TypedPayloadError;

    fn try_from(value: u32) -> Result<Self, Self::Error> {
        match value {
            0 => Ok(Self::None),
            1 => Ok(Self::Int32),
            2 => Ok(Self::Float64),
            _ => Err(TypedPayloadError::UnknownKind(value)),
        }
    }
}

#[derive(Clone, Copy, Debug, Eq, Hash, Ord, PartialEq, PartialOrd)]
pub struct TypedPayload {
    kind: PayloadKind,
    bits: u64,
}

impl TypedPayload {
    pub fn decode(kind: u32, bits: u64) -> Result<Self, TypedPayloadError> {
        let kind = PayloadKind::try_from(kind)?;
        match kind {
            PayloadKind::None if bits != 0 => return Err(TypedPayloadError::NoneBits(bits)),
            PayloadKind::Int32 if bits >> 32 != 0 => {
                return Err(TypedPayloadError::Int32HighBits(bits));
            }
            PayloadKind::Float64 => {
                let value = f64::from_bits(bits);
                if !value.is_finite() {
                    return Err(TypedPayloadError::FloatNotFinite(bits));
                }
                if bits == (-0.0_f64).to_bits() {
                    return Err(TypedPayloadError::FloatNegativeZero);
                }
            }
            _ => {}
        }
        Ok(Self { kind, bits })
    }

    #[must_use]
    pub const fn none() -> Self {
        Self {
            kind: PayloadKind::None,
            bits: 0,
        }
    }

    #[must_use]
    pub const fn int32(value: i32) -> Self {
        Self {
            kind: PayloadKind::Int32,
            bits: value as u32 as u64,
        }
    }

    pub fn float64(value: f64) -> Result<Self, TypedPayloadError> {
        Self::decode(PayloadKind::Float64 as u32, value.to_bits())
    }

    #[must_use]
    pub const fn kind(self) -> PayloadKind {
        self.kind
    }

    #[must_use]
    pub const fn bits(self) -> u64 {
        self.bits
    }

    #[must_use]
    pub fn bits_hex(self) -> String {
        format!("{:016x}", self.bits)
    }

    #[must_use]
    pub fn int32_value(self) -> Option<i32> {
        (self.kind == PayloadKind::Int32).then_some(self.bits as u32 as i32)
    }

    #[must_use]
    pub fn float64_value(self) -> Option<f64> {
        (self.kind == PayloadKind::Float64).then_some(f64::from_bits(self.bits))
    }

    #[must_use]
    pub fn json_value(self) -> Value {
        match self.kind {
            PayloadKind::None => Value::Null,
            PayloadKind::Int32 => Value::Number(Number::from(self.bits as u32 as i32)),
            PayloadKind::Float64 => Value::Number(
                Number::from_f64(f64::from_bits(self.bits))
                    .expect("canonical Float64 payload is finite"),
            ),
        }
    }

    #[must_use]
    pub fn display_value(self) -> String {
        match self.kind {
            PayloadKind::None => "none".to_owned(),
            PayloadKind::Int32 => format!("int32 {}", self.bits as u32 as i32),
            PayloadKind::Float64 => format!("float64 {}", f64::from_bits(self.bits)),
        }
    }

    #[must_use]
    pub fn display_with_bits(self) -> String {
        format!("{} [{}]", self.display_value(), self.bits_hex())
    }

    pub fn parse_json(kind: u32, bits: &str, value: &Value) -> Result<Self, TypedPayloadError> {
        let bits = parse_bits_hex(bits)?;
        let payload = Self::decode(kind, bits)?;
        let matches = match payload.kind {
            PayloadKind::None => value.is_null(),
            PayloadKind::Int32 => value.as_i64() == Some(payload.bits as u32 as i32 as i64),
            PayloadKind::Float64 => value
                .as_number()
                .filter(|number| number.is_f64())
                .and_then(Number::as_f64)
                .is_some_and(|number| number.to_bits() == payload.bits),
        };
        if matches {
            Ok(payload)
        } else {
            Err(TypedPayloadError::JsonValueMismatch)
        }
    }
}

fn parse_bits_hex(value: &str) -> Result<u64, TypedPayloadError> {
    if value.len() != 16
        || !value
            .bytes()
            .all(|byte| byte.is_ascii_digit() || (b'a'..=b'f').contains(&byte))
    {
        return Err(TypedPayloadError::BitsText(value.to_owned()));
    }
    u64::from_str_radix(value, 16).map_err(|_| TypedPayloadError::BitsText(value.to_owned()))
}

#[derive(Clone, Debug, Eq, Error, PartialEq)]
pub enum TypedPayloadError {
    #[error("payload kind {0} 未定义")]
    UnknownKind(u32),
    #[error("None payload bits 必须为零，实际为 {0:016x}")]
    NoneBits(u64),
    #[error("Int32 payload 高 32 位必须为零，实际为 {0:016x}")]
    Int32HighBits(u64),
    #[error("Float64 payload 必须有限，实际 bits 为 {0:016x}")]
    FloatNotFinite(u64),
    #[error("Float64 wire payload 不允许负零")]
    FloatNegativeZero,
    #[error("payloadBits 必须是 16 个小写十六进制字符，实际为 {0:?}")]
    BitsText(String),
    #[error("JSON payload 与 payloadKind/payloadBits 不一致")]
    JsonValueMismatch,
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    #[test]
    fn canonical_numeric_boundaries_round_trip() {
        for value in [i32::MIN, -1, 0, 1, i32::MAX] {
            let payload = TypedPayload::int32(value);
            assert_eq!(payload.int32_value(), Some(value));
            assert_eq!(payload.bits >> 32, 0);
            assert_eq!(
                TypedPayload::parse_json(1, &payload.bits_hex(), &json!(value)).unwrap(),
                payload
            );
        }
        for value in [
            -f64::MAX,
            -1.5,
            f64::MIN_POSITIVE,
            f64::from_bits(1),
            0.0,
            1.5,
            f64::MAX,
        ] {
            let payload = TypedPayload::float64(value).unwrap();
            let encoded = serde_json::to_string(&payload.json_value()).unwrap();
            let decoded: Value = serde_json::from_str(&encoded).unwrap();
            assert_eq!(
                TypedPayload::parse_json(2, &payload.bits_hex(), &decoded).unwrap(),
                payload
            );
        }
    }

    #[test]
    fn rejects_every_noncanonical_shape() {
        assert!(matches!(
            TypedPayload::decode(3, 0),
            Err(TypedPayloadError::UnknownKind(3))
        ));
        assert!(matches!(
            TypedPayload::decode(0, 1),
            Err(TypedPayloadError::NoneBits(1))
        ));
        assert!(matches!(
            TypedPayload::decode(1, 0xffff_ffff_0000_0000),
            Err(TypedPayloadError::Int32HighBits(_))
        ));
        for value in [f64::NAN, f64::INFINITY, f64::NEG_INFINITY] {
            assert!(matches!(
                TypedPayload::float64(value),
                Err(TypedPayloadError::FloatNotFinite(_))
            ));
        }
        assert_eq!(
            TypedPayload::float64(-0.0),
            Err(TypedPayloadError::FloatNegativeZero)
        );
        assert!(TypedPayload::parse_json(1, "0000000000000001", &json!(2)).is_err());
        assert!(TypedPayload::parse_json(2, "3FF0000000000000", &json!(1.0)).is_err());
        assert!(TypedPayload::parse_json(2, "3ff000000000000", &json!(1.0)).is_err());
        assert!(TypedPayload::parse_json(2, "3ff0000000000000", &json!(1)).is_err());
    }
}
