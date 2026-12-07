use std::fs;
use std::io::{Read, Write};
use std::net::{TcpListener, TcpStream};
use std::process::Command;
use std::sync::mpsc;
use std::thread;

fn main() {
    let args: Vec<String> = std::env::args().collect();
    if args.get(1).map(|s| s.as_str()) == Some("netprobe") {
        match TcpStream::connect("127.0.0.1:18082") {
            Ok(_) => println!("RUST_NET_OK"),
            Err(e) => {
                println!("RUST_NET_ERR errno={} kind={:?}", e.raw_os_error().unwrap_or(-1), e.kind());
                std::process::exit(1);
            }
        }
        return;
    }

    // 1. std::thread + mpsc
    let (tx, rx) = mpsc::channel();
    let mut handles = Vec::new();
    for tid in 0..4 {
        let txc = tx.clone();
        handles.push(thread::spawn(move || {
            for k in 0..5 {
                txc.send(tid * 10 + k).unwrap();
            }
        }));
    }
    drop(tx);
    let mut count = 0usize;
    let mut total = 0i32;
    for v in rx {
        count += 1;
        total += v;
    }
    for h in handles {
        h.join().unwrap();
    }
    assert_eq!(count, 20);
    println!("RUST_THREAD_MPSC_OK count={} sum={}", count, total);

    // 2. std::fs
    let p = "/tmp/rust_io.txt";
    fs::write(p, b"myos_rust_fs_ok\n").expect("fs::write");
    let got = fs::read_to_string(p).expect("fs::read_to_string");
    assert_eq!(got, "myos_rust_fs_ok\n");
    fs::remove_file(p).expect("fs::remove_file");
    println!("RUST_FS_OK");

    // 3. std::process
    let out = Command::new("/bin/echo")
        .arg("RUST_PROC_CHILD")
        .output()
        .expect("Command::output");
    assert!(out.status.success());
    let sout = String::from_utf8_lossy(&out.stdout);
    assert!(sout.contains("RUST_PROC_CHILD"));
    println!("RUST_PROCESS_OK out={}", sout.trim());

    // 4. std::net TCP loopback echo
    let listener = TcpListener::bind("127.0.0.1:18081").expect("TcpListener::bind");
    let srv = thread::spawn(move || {
        let (mut sock, _) = listener.accept().expect("accept");
        let mut buf = [0u8; 64];
        let n = sock.read(&mut buf).expect("srv read");
        sock.write_all(&buf[..n]).expect("srv write");
    });
    let mut cli = TcpStream::connect("127.0.0.1:18081").expect("TcpStream::connect");
    cli.write_all(b"RUST_PING").expect("cli write");
    let mut rbuf = [0u8; 64];
    let rn = cli.read(&mut rbuf).expect("cli read");
    assert_eq!(&rbuf[..rn], b"RUST_PING");
    srv.join().unwrap();
    println!("RUST_TCP_ECHO_OK");

    println!("RUST_ALL_TESTS_PASSED");
}
