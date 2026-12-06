use crate::SamplingError;
use std::{
    collections::HashMap,
    io::{BufRead, Read},
};

// A frame can contain a complete sampled waveform in one assignment.
const MAX_FRAME_BYTES: u64 = 256 * 1024 * 1024;
const MAX_FIELDS: usize = 256;

pub(crate) struct Frame(HashMap<String, String>);

impl Frame {
    pub(crate) fn read(
        reader: &mut impl BufRead,
        operation: &'static str,
    ) -> Result<Self, SamplingError> {
        let mut fields = HashMap::new();
        let mut remaining = MAX_FRAME_BYTES;
        loop {
            let mut bytes = Vec::new();
            let length = reader
                .by_ref()
                .take(remaining + 1)
                .read_until(b'\n', &mut bytes)
                .map_err(|error| SamplingError::transport(operation, error))?
                as u64;
            if length > remaining {
                return Err(Self::invalid("response exceeds size limit"));
            }
            if bytes.pop() != Some(b'\n') {
                return Err(SamplingError::transport(
                    operation,
                    "stdout closed before EOF",
                ));
            }
            remaining -= length;
            if bytes.last() == Some(&b'\r') {
                bytes.pop();
            }
            if bytes == b"EOF" {
                return Ok(Self(fields));
            }
            let line =
                String::from_utf8(bytes).map_err(|_| Self::invalid("response is not UTF-8"))?;
            let (name, value) = line
                .split_once('=')
                .ok_or_else(|| Self::invalid("expected an assignment"))?;
            let (name, value) = (name.trim(), value.trim());
            if name.is_empty()
                || !name
                    .bytes()
                    .all(|byte| byte.is_ascii_alphanumeric() || byte == b'_')
                || value.is_empty()
            {
                return Err(Self::invalid("invalid assignment"));
            }
            if fields.len() >= MAX_FIELDS || fields.contains_key(name) {
                return Err(Self::invalid(format!(
                    "unexpected repeated or excess field {name}"
                )));
            }
            fields.insert(name.to_owned(), value.to_owned());
        }
    }

    pub(crate) fn check_rejection(&self) -> Result<(), SamplingError> {
        if self.0.contains_key("error") && self.boolean("error")? {
            return Err(SamplingError::Rejected(self.string("message")?));
        }
        Ok(())
    }

    fn value(&self, field: &str) -> Result<&str, SamplingError> {
        self.0
            .get(field)
            .map(String::as_str)
            .ok_or_else(|| Self::invalid(format!("missing field {field}")))
    }

    pub(crate) fn boolean(&self, field: &str) -> Result<bool, SamplingError> {
        match self.value(field)? {
            "True" => Ok(true),
            "False" => Ok(false),
            _ => Err(Self::invalid(format!("invalid boolean {field}"))),
        }
    }

    pub(crate) fn string(&self, field: &str) -> Result<String, SamplingError> {
        let invalid = || Self::invalid(format!("invalid quoted string {field}"));
        let value = self
            .value(field)?
            .strip_prefix('"')
            .and_then(|s| s.strip_suffix('"'))
            .ok_or_else(invalid)?;
        let mut characters = value.chars();
        let mut text = String::new();
        while let Some(character) = characters.next() {
            text.push(match character {
                '\\' => match characters.next() {
                    Some('"') => '"',
                    Some('\\') => '\\',
                    Some('r') => '\r',
                    Some('n') => '\n',
                    Some('t') => '\t',
                    _ => return Err(invalid()),
                },
                '"' => return Err(invalid()),
                other => other,
            });
        }
        Ok(text)
    }

    pub(crate) fn number(&self, field: &str) -> Result<f64, SamplingError> {
        Self::finite(self.value(field)?, field)
    }

    pub(crate) fn nonnegative(&self, field: &str) -> Result<f64, SamplingError> {
        let value = self.number(field)?;
        if value >= 0.0 {
            Ok(value)
        } else {
            Err(Self::invalid(format!("negative field {field}")))
        }
    }

    pub(crate) fn positive(&self, field: &str) -> Result<f64, SamplingError> {
        let value = self.number(field)?;
        if value > 0.0 {
            Ok(value)
        } else {
            Err(Self::invalid(format!("nonpositive field {field}")))
        }
    }

    pub(crate) fn count(&self, field: &str) -> Result<u32, SamplingError> {
        self.value(field)?
            .parse()
            .map_err(|_| Self::invalid(format!("invalid count {field}")))
    }

    pub(crate) fn waveform(&self) -> Result<Vec<f64>, SamplingError> {
        let array = self
            .value("wave")?
            .strip_prefix('[')
            .and_then(|s| s.strip_suffix(']'))
            .ok_or_else(|| Self::invalid("invalid wave array"))?
            .trim();
        let entries = array.strip_suffix(',').unwrap_or(array);
        let wave: Vec<f64> = entries
            .split(',')
            .map(|entry| Self::finite(entry.trim(), "wave sample"))
            .collect::<Result<_, _>>()?;
        if wave.len() < 2 {
            return Err(Self::invalid("wave contains fewer than two samples"));
        }
        Ok(wave)
    }

    fn finite(value: &str, field: &str) -> Result<f64, SamplingError> {
        value
            .parse::<f64>()
            .ok()
            .filter(|number| number.is_finite())
            .ok_or_else(|| Self::invalid(format!("invalid finite number {field}")))
    }

    fn invalid(message: impl Into<String>) -> SamplingError {
        SamplingError::Protocol(message.into())
    }
}
