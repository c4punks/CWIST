use cwist::Error;
use std::net::TcpListener;
use std::sync::mpsc::{Receiver, RecvTimeoutError};
use std::time::{Duration, Instant};

/// Match CWIST's wildcard bind. A loopback-only probe can miss a port
/// already in use on another interface.
pub fn free_port() -> u16 {
    TcpListener::bind("0.0.0.0:0")
        .unwrap()
        .local_addr()
        .unwrap()
        .port()
}

/// The port can still be taken after the probe socket closes. Wait on the
/// listen result between probes so a failed bind reports its own error.
#[track_caller]
pub fn wait_until_up<T>(
    done: &Receiver<Result<(), Error>>,
    mut probe: impl FnMut() -> Option<T>,
) -> T {
    let deadline = Instant::now() + Duration::from_secs(10);
    loop {
        match done.recv_timeout(Duration::from_millis(25)) {
            Ok(Err(err)) => panic!("listen failed: {err:?}"),
            Ok(Ok(())) => panic!("listen returned before the server was ready"),
            Err(RecvTimeoutError::Disconnected) => panic!("server thread exited without a result"),
            Err(RecvTimeoutError::Timeout) => {}
        }
        if Instant::now() >= deadline {
            // Leave the process ready for the next test even if the probe timed out.
            cwist::shutdown();
            let _ = done.recv_timeout(Duration::from_secs(15));
            panic!("server did not come up");
        }
        if let Some(value) = probe() {
            return value;
        }
    }
}
