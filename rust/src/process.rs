use crate::{SamplerConfig, SamplingError, protocol::Frame};
use std::{
    fs::OpenOptions,
    io::{BufReader, Write},
    path::Path,
    process::{Child, Command, Stdio},
    sync::mpsc::{self, RecvTimeoutError, SyncSender},
    thread::{self, JoinHandle},
    time::{Duration, Instant},
};

struct Request {
    operation: &'static str,
    command: String,
    reply: SyncSender<Result<Frame, SamplingError>>,
}

pub(crate) struct Process {
    child: Child,
    requests: Option<SyncSender<Request>>,
    worker: Option<JoinHandle<()>>,
}

impl Process {
    pub(crate) fn spawn(config: &SamplerConfig, executable: &Path) -> Result<Self, SamplingError> {
        let log_path = config.working_dir.join("half-sample.stderr.log");
        let log = OpenOptions::new()
            .create(true)
            .append(true)
            .open(&log_path)
            .map_err(|error| {
                SamplingError::transport(
                    "open stderr log",
                    format!("{}: {error}", log_path.display()),
                )
            })?;
        let mut command = Command::new(executable);
        command
            .args(&config.args)
            .current_dir(&config.working_dir)
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::from(log));
        #[cfg(windows)]
        {
            use std::os::windows::process::CommandExt;
            const CREATE_NO_WINDOW: u32 = 0x0800_0000;
            command.creation_flags(CREATE_NO_WINDOW);
        }
        let mut child = command.spawn().map_err(|error| {
            SamplingError::transport("spawn", format!("{}: {error}", executable.display()))
        })?;
        let mut input = child.stdin.take().expect("piped stdin");
        let mut output = BufReader::new(child.stdout.take().expect("piped stdout"));
        let (sender, receiver) = mpsc::sync_channel::<Request>(1);
        let mut process = Self {
            child,
            requests: Some(sender),
            worker: None,
        };
        let worker = thread::Builder::new()
            .name("half-sample-protocol".into())
            .spawn(move || {
                while let Ok(request) = receiver.recv() {
                    let response = writeln!(input, "{}", request.command)
                        .and_then(|()| input.flush())
                        .map_err(|error| SamplingError::transport(request.operation, error))
                        .and_then(|()| Frame::read(&mut output, request.operation));
                    let failed = response.is_err();
                    let _ = request.reply.send(response);
                    if failed {
                        break;
                    }
                }
            });
        match worker {
            Ok(worker) => {
                process.worker = Some(worker);
                Ok(process)
            }
            Err(error) => {
                process.stop(config.cancellation_timeout)?;
                Err(SamplingError::transport("start protocol reader", error))
            }
        }
    }

    pub(crate) fn running(&mut self) -> Result<bool, SamplingError> {
        self.child
            .try_wait()
            .map(|status| status.is_none())
            .map_err(|error| SamplingError::transport("check child status", error))
    }

    pub(crate) fn request(
        &self,
        operation: &'static str,
        command: String,
        deadline: Instant,
        canceled: impl Fn() -> bool,
    ) -> Result<Frame, SamplingError> {
        if canceled() {
            return Err(SamplingError::Interrupted);
        }
        if Instant::now() >= deadline {
            return Err(SamplingError::Timeout(operation));
        }
        let (reply, responses) = mpsc::sync_channel(1);
        self.requests
            .as_ref()
            .expect("running process has a sender")
            .try_send(Request {
                operation,
                command,
                reply,
            })
            .map_err(|error| SamplingError::transport(operation, error))?;
        loop {
            if canceled() {
                return Err(SamplingError::Interrupted);
            }
            let remaining = deadline.saturating_duration_since(Instant::now());
            if remaining.is_zero() {
                return Err(SamplingError::Timeout(operation));
            }
            match responses.recv_timeout(remaining.min(Duration::from_millis(50))) {
                Ok(response) => {
                    let frame = response?;
                    frame.check_rejection()?;
                    return Ok(frame);
                }
                Err(RecvTimeoutError::Timeout) => continue,
                Err(error) => return Err(SamplingError::transport(operation, error)),
            }
        }
    }

    pub(crate) fn stop(&mut self, timeout: Duration) -> Result<(), SamplingError> {
        let deadline = Instant::now() + timeout;
        self.requests.take();
        if self.running()? {
            if let Err(error) = self.child.kill() {
                if self.running()? {
                    return Err(SamplingError::transport("terminate child", error));
                }
            }
            while self.running()? {
                if Instant::now() >= deadline {
                    return Err(SamplingError::Timeout("terminate child"));
                }
                thread::sleep(Duration::from_millis(5));
            }
        }
        if let Some(worker) = &self.worker {
            while !worker.is_finished() {
                if Instant::now() >= deadline {
                    return Err(SamplingError::Timeout("drain child output"));
                }
                thread::sleep(Duration::from_millis(5));
            }
        }
        if let Some(worker) = self.worker.take() {
            worker.join().map_err(|_| {
                SamplingError::transport("drain child output", "protocol worker panicked")
            })?;
        }
        Ok(())
    }
}
