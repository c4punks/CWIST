//! Work package 6 (Utilities): sequenced chunks and their authenticated
//! envelope, the CSS helpers, templates, JWT leeway and chunks, the
//! internal log, schema validation, JSON healing and request binding.

use cwist::css::{self, CssConfig, Hsl, Rgb};
use cwist::seq::{self, auth, Assembler, Chunk};
use cwist::template::{self, ErrorKind};
use cwist::validation::{
    heal, BindField, BindSchema, BoundValue, FieldType, HealOptions, Schema, MAX_ALIASES,
};
use cwist::{App, Db, Error, LogLevel};
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::Arc;

fn request(method: &str, target: &str, extra: &str, body: &str) -> Vec<u8> {
    format!(
        "{method} {target} HTTP/1.1\r\nHost: localhost\r\n{extra}Content-Length: {}\r\n\r\n{body}",
        body.len()
    )
    .into_bytes()
}

fn send(app: &App, method: &str, target: &str, extra: &str, body: &str) -> String {
    String::from_utf8_lossy(
        &app.dispatch(&request(method, target, extra, body))
            .expect("dispatch"),
    )
    .into_owned()
}

fn status(response: &str) -> u16 {
    response
        .split(' ')
        .nth(1)
        .and_then(|s| s.parse().ok())
        .unwrap_or(0)
}

fn body(response: &str) -> &str {
    response.split_once("\r\n\r\n").map_or("", |(_, b)| b)
}

fn tmp_dir(name: &str) -> std::path::PathBuf {
    let dir = std::env::temp_dir().join(format!("cwist-rs-util-{name}-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    dir
}

#[test]
fn seq_splits_and_reassembles_out_of_order() {
    let message: Vec<u8> = (0..1000u32).map(|i| (i % 251) as u8).collect();
    let chunks = seq::split(&message, 64).expect("split");
    assert_eq!(chunks.len(), 16);
    assert!(seq::split(&message, 0).is_none());

    let first = Chunk::parse(&chunks[0]).expect("parse");
    assert_eq!((first.seq, first.total, first.chunk_size), (1, 16, 64));
    assert_eq!(first.payload, &message[..64]);
    assert_eq!(
        seq::build_header(1, 16, 64, 64),
        chunks[0][..seq::HEADER_SIZE]
    );
    let last = Chunk::parse(&chunks[15]).expect("parse");
    assert_eq!(last.payload.len(), 1000 - 15 * 64);
    assert!(Chunk::parse(b"short").is_none());
    assert!(Chunk::parse(&chunks[0][..chunks[0].len() - 1]).is_none());

    let mut assembler = Assembler::with_limit(4096).expect("assembler");
    assert!(assembler.missing().is_empty());
    assert!(assembler.data().is_none());
    // Reverse order, skipping chunks 3 and 7, with a duplicate.
    for raw in chunks.iter().rev() {
        let chunk = Chunk::parse(raw).unwrap();
        if chunk.seq == 3 || chunk.seq == 7 {
            continue;
        }
        assert!(assembler.feed(&chunk));
    }
    assert!(assembler.feed(&Chunk::parse(&chunks[0]).unwrap()));
    assert!(!assembler.is_complete());
    assert_eq!(assembler.missing(), [3, 7]);
    assert!(assembler.data().is_none());
    // A chunk of another layout does not fit.
    let other = seq::split(b"another message", 4).unwrap();
    assert!(!assembler.feed(&Chunk::parse(&other[0]).unwrap()));
    for seq in [3usize, 7] {
        assert!(assembler.feed(&Chunk::parse(&chunks[seq - 1]).unwrap()));
    }
    assert!(assembler.is_complete());
    assert!(assembler.missing().is_empty());
    assert_eq!(assembler.data(), Some(&message[..]));

    assembler.reset();
    assert!(!assembler.is_complete());
    for raw in &other {
        assert!(assembler.feed(&Chunk::parse(raw).unwrap()));
    }
    assert_eq!(assembler.data(), Some(&b"another message"[..]));

    // The limit rejects uncompletable oversized messages up front before allocating.
    let mut small = Assembler::with_limit(128).unwrap();
    assert!(!small.feed(&Chunk::parse(&chunks[0]).unwrap()));
    assert!(!small.feed(&Chunk::parse(&chunks[1]).unwrap()));
    assert!(!small.feed(&Chunk::parse(&chunks[2]).unwrap()));
    assert!(!small.is_complete());
    let mut unlimited = Assembler::new().unwrap();
    assert!(unlimited.feed(&Chunk::parse(&chunks[0]).unwrap()));
}

#[test]
fn seq_auth_rejects_tampering_and_replays() {
    let key = [9u8; auth::KEY_SIZE];
    let session = [1u8; auth::SESSION_ID_SIZE];
    let sender = auth::Context::new(&key, &session, 64).expect("sender");
    let receiver = auth::Context::new(&key, &session, 64).expect("receiver");
    assert!(auth::Context::new(&key, &session, 0).is_none());

    let message_id = auth::random_message_id().expect("id");
    assert_ne!(auth::random_message_id().unwrap(), message_id);
    let chunks = seq::split(b"authenticated payload", 8).unwrap();
    let mut assembler = Assembler::with_limit(1024).unwrap();
    let mut first_envelope = Vec::new();
    for raw in &chunks {
        let nonce = auth::random_nonce().expect("nonce");
        let envelope = sender.wrap(&message_id, &nonce, raw).expect("wrap");
        assert!(envelope.len() > raw.len());
        let (id, chunk) = receiver.unwrap(&envelope).expect("unwrap");
        assert_eq!(id, message_id);
        assert!(assembler.feed(&chunk));
        if first_envelope.is_empty() {
            first_envelope = envelope;
        }
    }
    assert_eq!(assembler.data(), Some(&b"authenticated payload"[..]));

    // The same envelope again: its nonce was consumed.
    assert!(receiver.unwrap(&first_envelope).is_none());
    // A changed byte breaks the tag.
    let nonce = auth::random_nonce().unwrap();
    let mut tampered = sender.wrap(&message_id, &nonce, &chunks[0]).unwrap();
    let last = tampered.len() - 1;
    tampered[last] ^= 1;
    assert!(receiver.unwrap(&tampered).is_none());
    assert!(receiver.unwrap(b"garbage").is_none());
    // Another key or session does not verify.
    let stranger = auth::Context::new(&[8u8; auth::KEY_SIZE], &session, 64).unwrap();
    let fresh = sender
        .wrap(&message_id, &auth::random_nonce().unwrap(), &chunks[0])
        .unwrap();
    assert!(stranger.unwrap(&fresh).is_none());
    // Not a chunk.
    assert!(sender.wrap(&message_id, &nonce, b"xx").is_none());

    // Once complete, the message id is refused even with a new nonce.
    receiver.mark_complete(&message_id);
    let late = sender
        .wrap(&message_id, &auth::random_nonce().unwrap(), &chunks[0])
        .unwrap();
    assert!(receiver.unwrap(&late).is_none());

    // Shared across threads.
    let receiver = Arc::new(receiver);
    let sender = Arc::new(sender);
    let workers: Vec<_> = (0..4)
        .map(|_| {
            let (sender, receiver) = (Arc::clone(&sender), Arc::clone(&receiver));
            let chunk = chunks[0].clone();
            std::thread::spawn(move || {
                let id = auth::random_message_id().unwrap();
                let envelope = sender
                    .wrap(&id, &auth::random_nonce().unwrap(), &chunk)
                    .unwrap();
                receiver.unwrap(&envelope).is_some()
            })
        })
        .collect();
    for w in workers {
        assert!(w.join().unwrap());
    }
}

#[test]
fn css_colors_generator_minifier_and_scope() {
    let red = Rgb::from_hex("#FF0000").unwrap();
    assert_eq!(red, Rgb { r: 255, g: 0, b: 0 });
    assert_eq!(Rgb::from_hex("0f0").unwrap(), Rgb { r: 0, g: 255, b: 0 });
    assert_eq!(Rgb::from_hex("not a color").unwrap(), Rgb::default());
    assert!(matches!(Rgb::from_hex("a\0b"), Err(Error::InteriorNul(_))));
    assert_eq!(red.to_hex().to_ascii_uppercase(), "#FF0000");
    let hsl = red.to_hsl();
    assert!(hsl.h.abs() < 0.5 && (hsl.s - 1.0).abs() < 0.01 && (hsl.l - 0.5).abs() < 0.01);
    assert_eq!(hsl.to_rgb(), red);
    assert_eq!(
        Hsl {
            h: 240.0,
            s: 1.0,
            l: 0.5
        }
        .to_rgb(),
        Rgb { r: 0, g: 0, b: 255 }
    );

    let mut config = CssConfig::default();
    assert!(config.roundness_px > 0.0 && config.spacing_base_px > 0.0);
    config.primary_color = red;
    let variables = config.variables().unwrap();
    assert!(variables.contains(":root"), "{variables}");
    assert!(
        variables.to_ascii_lowercase().contains("#ff0000"),
        "{variables}"
    );
    let utilities = config.utility_classes().unwrap();
    assert!(utilities.contains('.'), "{utilities}");
    let sheet = config.stylesheet().unwrap();
    assert!(sheet.contains(":root") && sheet.len() >= variables.len());
    config.dark_mode = true;
    assert_ne!(config.variables().unwrap(), variables);

    assert_eq!(
        css::minify("a { color: red ; }\n/* note */\nb{margin:0;}").unwrap(),
        "a{color:red}b{margin:0}"
    );
    assert!(css::minify("/*! keep */a{}")
        .unwrap()
        .contains("/*! keep */"));
    assert_eq!(
        css::bundle(&["a { color: red; }", "b { color: blue; }"], true).unwrap(),
        "a{color:red}b{color:blue}"
    );
    // Every part is followed by a newline.
    assert_eq!(css::bundle(&["a{}", "b{}"], false).unwrap(), "a{}\nb{}\n");
    assert_eq!(css::bundle(&[], true).unwrap(), "");
    assert!(matches!(css::minify("a\0b"), Err(Error::InteriorNul(_))));

    let mut scope = css::Scope::new("Card").unwrap();
    let button = scope.class("btn").unwrap();
    assert!(
        button.starts_with("btn-") && button.len() == "btn-".len() + 8,
        "{button}"
    );
    assert_eq!(scope.class("btn").unwrap(), button);
    scope.add_rule("btn", "padding: 4px; color: red;").unwrap();
    scope.add_rule("unused", "color: blue;").unwrap();
    let title = scope.class("title").unwrap();
    let sheet = scope.stylesheet().unwrap();
    assert!(sheet.contains(&format!(".{button}")), "{sheet}");
    assert!(sheet.contains("padding: 4px"), "{sheet}");
    // No rule: "title" has no declarations, "unused" was never requested.
    assert!(
        !sheet.contains(&title) && !sheet.contains("blue"),
        "{sheet}"
    );
    assert!(scope.class("1bad").is_err());
    assert!(scope.class("--custom").is_err());
    assert!(scope
        .add_rule("btn", "color: red; } body { display: none")
        .is_err());
    assert!(scope.add_rule("btn", "</style>").is_err());
    assert!(matches!(scope.class("a\0b"), Err(Error::InteriorNul(_))));
    // Another component gets another suffix.
    let mut other = css::Scope::new("List").unwrap();
    assert_ne!(other.class("btn").unwrap(), button);
}

#[test]
fn templates_render_and_report_errors() {
    let context = r#"{"name":"<Ada>","admin":true,"items":[{"t":"a"},{"t":"b"}],"raw":"<b>x</b>"}"#;
    assert_eq!(
        template::render("Hi {{ name }}!", Some(context)).unwrap(),
        "Hi &lt;Ada&gt;!"
    );
    assert_eq!(
        template::render(
            "{% if admin %}A{% else %}U{% endif %}{% for i in items %}[{{ i.t | upper }}]{% endfor %}{{ raw | safe }}",
            Some(context)
        )
        .unwrap(),
        "A[A][B]<b>x</b>"
    );
    assert_eq!(template::render("plain", None).unwrap(), "plain");

    let unclosed = template::render("x {{ name", Some(context)).unwrap_err();
    assert_eq!(unclosed.kind, ErrorKind::UnclosedTag);
    assert_eq!(unclosed.byte_offset, 2);
    assert!(unclosed.to_string().contains("byte 2"));
    let block = template::render("{% if admin %}never closed", Some(context)).unwrap_err();
    assert_eq!(block.kind, ErrorKind::UnclosedBlock);
    assert_eq!(
        template::render("x", Some("{not json")).unwrap_err().kind,
        ErrorKind::InvalidArgument
    );
    assert_eq!(
        template::render("a\0b", None).unwrap_err().kind,
        ErrorKind::InvalidArgument
    );

    let root = tmp_dir("tpl");
    let outside = tmp_dir("tpl-outside");
    std::fs::write(root.join("partial.html"), "<p>{{ name }}</p>").unwrap();
    std::fs::write(
        root.join("page.html"),
        "<h1>{% include \"partial.html\" %}</h1>",
    )
    .unwrap();
    std::fs::write(outside.join("secret.html"), "secret").unwrap();
    let page = root.join("page.html");
    let root_str = root.to_str().unwrap();
    let expected = "<h1><p>&lt;Ada&gt;</p></h1>";
    assert_eq!(
        template::render_file(page.to_str().unwrap(), Some(context)).unwrap(),
        expected
    );
    assert_eq!(
        template::render_file_rooted(page.to_str().unwrap(), Some(context), root_str).unwrap(),
        expected
    );
    assert_eq!(
        template::render_rooted("{% include \"partial.html\" %}", Some(context), root_str).unwrap(),
        "<p>&lt;Ada&gt;</p>"
    );
    let missing = template::render_file("/nonexistent/x.html", None).unwrap_err();
    assert_eq!(missing.kind, ErrorKind::Io);

    // An include outside the root is refused.
    let escape = format!(
        "{{% include \"{}\" %}}",
        outside.join("secret.html").display()
    );
    let forbidden = template::render_rooted(&escape, None, root_str).unwrap_err();
    assert_eq!(forbidden.kind, ErrorKind::Forbidden);
    std::fs::write(root.join("escape.html"), &escape).unwrap();
    assert_eq!(
        template::render_file_rooted(root.join("escape.html").to_str().unwrap(), None, root_str)
            .unwrap_err()
            .kind,
        ErrorKind::Forbidden
    );
    // Without a root the same include is read.
    assert_eq!(template::render(&escape, None).unwrap(), "secret");
    assert_eq!(
        template::render_rooted("x", None, "/nonexistent/root")
            .unwrap_err()
            .kind,
        ErrorKind::InvalidArgument
    );
    let _ = std::fs::remove_dir_all(&root);
    let _ = std::fs::remove_dir_all(&outside);
}

#[test]
fn jwt_leeway_and_chunks() {
    let secret = "0123456789abcdef0123456789abcdef";
    let now = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap()
        .as_secs();
    // Expired five seconds ago.
    let expired = cwist::sign(&format!(r#"{{"sub":"1","exp":{}}}"#, now - 5), secret, 0).unwrap();
    assert!(cwist::verify(&expired, secret).is_err());
    assert!(cwist::verify_with_leeway(&expired, secret, 0).is_err());
    let claims = cwist::verify_with_leeway(&expired, secret, 60).expect("within leeway");
    assert_eq!(claims.get("sub"), Some("1"));
    assert!(cwist::verify_with_leeway(&expired, secret, -1).is_err());
    assert!(cwist::verify_with_leeway(&expired, "another secret another secret!!!", 60).is_err());
    assert!(matches!(
        cwist::verify_with_leeway("a\0b", secret, 0),
        Err(Error::InteriorNul(_))
    ));

    let token = cwist::sign(r#"{"sub":"42"}"#, secret, 60).unwrap();
    let chunks = cwist::jwt_split_chunks(&token, 16).unwrap();
    assert!(chunks.len() > 1);
    assert!(chunks.iter().all(|c| c.len() <= 16 + 8));
    let mut shuffled: Vec<&[u8]> = chunks.iter().map(Vec::as_slice).collect();
    shuffled.reverse();
    shuffled.push(&chunks[0]);
    assert_eq!(cwist::jwt_join_chunks(&shuffled).unwrap(), token);
    assert_eq!(
        cwist::jwt_verify_chunks(&shuffled, secret)
            .unwrap()
            .get("sub"),
        Some("42")
    );
    // A missing chunk, a wrong secret, no chunks, garbage.
    assert!(cwist::jwt_join_chunks(&shuffled[..2]).is_err());
    assert!(cwist::jwt_verify_chunks(&shuffled[..2], secret).is_err());
    assert!(cwist::jwt_verify_chunks(&shuffled, "another secret another secret!!!").is_err());
    assert!(cwist::jwt_join_chunks(&[]).is_err());
    assert!(cwist::jwt_join_chunks(&[b"garbage"]).is_err());
    assert!(cwist::jwt_split_chunks(&token, 0).is_err());

    let signed = cwist::jwt_sign_chunks(r#"{"sub":"7"}"#, secret, 60, 32).unwrap();
    let views: Vec<&[u8]> = signed.iter().map(Vec::as_slice).collect();
    assert_eq!(
        cwist::jwt_verify_chunks(&views, secret).unwrap().get("sub"),
        Some("7")
    );
    assert!(cwist::jwt_sign_chunks("{}", secret, 60, 0).is_err());
    assert!(matches!(
        cwist::jwt_sign_chunks("a\0b", secret, 60, 16),
        Err(Error::InteriorNul(_))
    ));
}

#[test]
fn internal_log_writes_verbatim() {
    cwist::log_init_from_env();
    cwist::log_write(LogLevel::Info, "100% literal %s %n text").unwrap();
    cwist::log_write(LogLevel::Debug, "").unwrap();
    assert!(matches!(
        cwist::log_write(LogLevel::Error, "a\0b"),
        Err(Error::InteriorNul(_))
    ));
}

fn user_schema() -> Schema {
    Schema::new()
        .field_with_aliases("user_id", &["userId", "uid"], FieldType::Int, true)
        .unwrap()
        .field("name", FieldType::String, true)
        .unwrap()
        .field_with_aliases("active", &["is_active"], FieldType::Bool, false)
        .unwrap()
        .field("tags", FieldType::Array, false)
        .unwrap()
        .field("profile", FieldType::Object, false)
        .unwrap()
        .field("score", FieldType::Float, false)
        .unwrap()
}

#[test]
fn schema_validates_strictly_and_aligns() {
    let schema = user_schema();
    schema
        .validate(r#"{"user_id":1,"name":"a","active":true,"tags":[],"profile":{},"score":1.5}"#)
        .unwrap();
    let errors = schema
        .validate(r#"{"user_id":"1","active":"yes"}"#)
        .unwrap_err();
    let fields: Vec<&str> = errors.errors().iter().map(|e| e.field.as_str()).collect();
    assert!(fields.contains(&"user_id") && fields.contains(&"name") && fields.contains(&"active"));
    assert!(errors.to_string().contains("name"));
    errors.print();
    let syntax = schema.validate("{not json").unwrap_err();
    assert_eq!(syntax.errors()[0].field, "(root)");
    syntax.print();

    assert_eq!(
        schema
            .parse(r#" { "user_id" : 7, "name" : "x" } "#)
            .unwrap(),
        r#"{"user_id":7,"name":"x"}"#
    );
    assert!(schema.parse(r#"{"user_id":7}"#).is_err());
    assert!(schema.parse("[1,2]").is_err());
    assert!(schema.parse("{not json").is_err());
    assert!(schema.parse("a\0b").is_err());

    let aligned = schema
        .align(r#"{"userId":"12","name":"x","is_active":"true"}"#)
        .unwrap();
    // A renamed field moves to the end of the object.
    assert_eq!(aligned.json, r#"{"name":"x","user_id":12,"active":true}"#);
    assert!(aligned.changed >= 2);
    assert!(!aligned.log.is_empty());
    schema.validate(&aligned.json).unwrap();
    let untouched = schema.align(r#"{"user_id":1,"name":"x"}"#).unwrap();
    assert_eq!(untouched.changed, 0);
    assert!(schema.align("{not json").is_err());

    let too_many = vec!["a"; MAX_ALIASES + 1];
    assert!(Schema::new()
        .field_with_aliases("x", &too_many, FieldType::Int, false)
        .is_err());
    assert!(matches!(
        Schema::new().field("a\0b", FieldType::Int, false),
        Err(Error::InteriorNul(_))
    ));
}

#[test]
fn json_heal_levels() {
    // Valid input is returned as it is.
    let valid = heal(r#"{"a":1}"#, None).unwrap();
    assert_eq!(valid.json.as_deref(), Some(r#"{"a":1}"#));
    assert!(!valid.healed);

    // Level 1: syntax.
    let syntax = heal("{\"a\": 1, // note\n \"b\": [1, 2,], }", None).unwrap();
    assert_eq!(syntax.json.as_deref(), Some(r#"{"a":1,"b":[1,2]}"#));
    assert!(syntax.healed);
    assert_eq!(syntax.level, 1);
    assert!(syntax.confidence > 0.0 && !syntax.log.is_empty());

    // Level 2: schema alignment on top.
    let schema = user_schema();
    let options = HealOptions {
        schema: Some(&schema),
        ..Default::default()
    };
    let aligned = heal(r#"{"uid":"5","name":"x",}"#, Some(&options)).unwrap();
    assert_eq!(aligned.json.as_deref(), Some(r#"{"name":"x","user_id":5}"#));
    assert_eq!(aligned.level, 2);

    // Level 3: the deep-recovery function, only when the others fail.
    let calls = AtomicUsize::new(0);
    let deep = |broken: &str| {
        calls.fetch_add(1, Ordering::SeqCst);
        assert!(broken.contains("garbage"));
        Some(r#"{"user_id":9,"name":"deep"}"#.to_owned())
    };
    let options = HealOptions {
        threshold: 0.1,
        schema: Some(&schema),
        deep: Some(&deep),
    };
    let recovered = heal("<<< garbage >>>", Some(&options)).unwrap();
    assert_eq!(calls.load(Ordering::SeqCst), 1);
    assert_eq!(recovered.level, 3);
    assert_eq!(
        recovered.json.as_deref(),
        Some(r#"{"user_id":9,"name":"deep"}"#)
    );
    heal(r#"{"a":1}"#, Some(&options)).unwrap();
    assert_eq!(
        calls.load(Ordering::SeqCst),
        1,
        "not called for valid input"
    );

    // Without it, and with one that fails or panics, nothing is recovered.
    assert_eq!(heal("<<< garbage >>>", None).unwrap().json, None);
    let refuses = |_: &str| None;
    let panics = |_: &str| -> Option<String> { panic!("deep recovery failure") };
    let nul = |_: &str| Some("a\0b".to_owned());
    for deep in [&refuses as cwist::validation::DeepHeal<'_>, &panics, &nul] {
        let options = HealOptions {
            deep: Some(deep),
            ..Default::default()
        };
        assert_eq!(heal("<<< garbage >>>", Some(&options)).unwrap().json, None);
    }
    assert!(matches!(heal("a\0b", None), Err(Error::InteriorNul(_))));
}

#[test]
fn database_heals_on_insert_and_filters_on_query() {
    let db = Db::open(":memory:").unwrap();
    db.exec("CREATE TABLE users (user_id INTEGER, name TEXT)")
        .unwrap();
    let schema = Schema::new()
        .field_with_aliases("user_id", &["uid"], FieldType::Int, true)
        .unwrap()
        .field("name", FieldType::String, true)
        .unwrap();
    db.insert_healed(
        "users",
        r#"{"uid":"3","name":"healed",}"#,
        Some(&schema),
        None,
    )
    .unwrap();
    db.insert_healed("users", r#"{"user_id":4,"name":"plain"}"#, None, None)
        .unwrap();
    // Required field missing after healing.
    assert!(db
        .insert_healed("users", r#"{"uid":5}"#, Some(&schema), None)
        .is_err());
    assert!(db
        .insert_healed("users", "<<< garbage >>>", Some(&schema), None)
        .is_err());
    let strict = HealOptions {
        threshold: 1.0,
        ..Default::default()
    };
    assert!(db
        .insert_healed(
            "missing_table",
            r#"{"user_id":1,"name":"x"}"#,
            None,
            Some(&strict)
        )
        .is_err());
    assert!(matches!(
        db.insert_healed("us\0ers", "{}", None, None),
        Err(Error::InteriorNul(_))
    ));
    let rows = db
        .query("SELECT user_id, name FROM users ORDER BY user_id")
        .unwrap();
    assert!(rows.contains("healed") && rows.contains("plain"), "{rows}");

    // Rows that do not match the schema are left out.
    db.exec("INSERT INTO users (user_id, name) VALUES (9, NULL)")
        .unwrap();
    let name_only = Schema::new()
        .field("name", FieldType::String, true)
        .unwrap();
    let all = db.query_strict("SELECT name FROM users", None).unwrap();
    let strict = db
        .query_strict("SELECT name FROM users", Some(&name_only))
        .unwrap();
    assert_eq!(all.matches("name").count(), 3, "{all}");
    assert_eq!(strict.matches("name").count(), 2, "{strict}");
    assert!(db.query_strict("SELECT * FROM missing", None).is_err());
}

#[test]
fn request_binding_converts_and_validates() {
    let custom_calls = Arc::new(AtomicUsize::new(0));
    let counter = Arc::clone(&custom_calls);
    let schema = Arc::new(
        BindSchema::new(vec![
            BindField::string("name", 16)
                .required()
                .min_len(2)
                .max_len(8),
            BindField::int("age")
                .required()
                .min_value(0.0)
                .max_value(150.0),
            BindField::uint("count"),
            BindField::float("ratio"),
            BindField::bool("admin"),
            BindField::string("email", 64).email().message("bad email"),
            BindField::string("code", 8).pattern("[A-Z]{3}[0-9]+"),
            BindField::json("meta"),
            BindField::string("even", 8).custom(move |v| {
                counter.fetch_add(1, Ordering::SeqCst);
                assert_ne!(v, "boom", "custom rule failure");
                v.len() % 2 == 0
            }),
        ])
        .unwrap(),
    );

    let mut app = App::new().unwrap();
    let json_schema = Arc::clone(&schema);
    app.post("/json", move |req, res| match req.bind_json(&json_schema) {
        Ok(bound) => {
            let line = format!(
                "{}|{}|{}|{}|{}|{}|{}|{}|{}",
                bound.text("name").unwrap(),
                bound.int("age").unwrap(),
                bound.uint("count").unwrap(),
                bound.float("ratio").unwrap(),
                bound.bool("admin").unwrap(),
                bound.text("email").unwrap(),
                bound.text("code").unwrap(),
                bound.json("meta").unwrap_or("-"),
                bound.text("even").unwrap(),
            );
            assert_eq!(bound.iter().count(), 9);
            assert_eq!(
                bound.get("age"),
                Some(&BoundValue::Int(bound.int("age").unwrap()))
            );
            assert!(bound.int("name").is_none() && bound.get("nope").is_none());
            res.set_body(line).unwrap();
        }
        Err(errors) => {
            let fields: Vec<String> = errors
                .errors()
                .iter()
                .map(|e| format!("{}={}", e.field, e.message))
                .collect();
            res.add_header("X-Bind-Errors", &fields.join(";")).unwrap();
            assert!(!errors.to_string().is_empty());
            errors.write_response(res).unwrap();
        }
    })
    .unwrap();
    let or_400_schema = Arc::clone(&schema);
    app.post("/json400", move |req, res| {
        if let Some(bound) = req.bind_json_or_400(res, &or_400_schema) {
            res.set_body(bound.text("name").unwrap()).unwrap();
        }
    })
    .unwrap();
    let form_schema = Arc::clone(&schema);
    app.post("/form", move |req, res| match req.bind_form(&form_schema) {
        Ok(bound) => res
            .set_body(format!(
                "{}|{}",
                bound.text("name").unwrap(),
                bound.int("age").unwrap()
            ))
            .unwrap(),
        Err(errors) => errors.write_response(res).unwrap(),
    })
    .unwrap();
    let query_schema = Arc::new(
        BindSchema::new(vec![
            BindField::uint("page").required(),
            BindField::string("q", 32),
        ])
        .unwrap(),
    );
    let query_schema_400 = Arc::clone(&query_schema);
    app.get("/query", move |req, res| {
        match req.bind_query(&query_schema) {
            Ok(bound) => res
                .set_body(format!(
                    "{}|{}",
                    bound.uint("page").unwrap(),
                    bound.text("q").unwrap()
                ))
                .unwrap(),
            Err(errors) => errors.write_response(res).unwrap(),
        }
    })
    .unwrap();
    app.get("/query400", move |req, res| {
        if let Some(bound) = req.bind_query_or_400(res, &query_schema_400) {
            res.set_body(bound.uint("page").unwrap().to_string())
                .unwrap();
        }
    })
    .unwrap();

    let json = "Content-Type: application/json\r\n";
    let full = r#"{"name":"Ada","age":36,"count":7,"ratio":0.5,"admin":true,"email":"ada@example.com","code":"ABC123","meta":{"k":[1,2]},"even":"ab"}"#;
    let ok = send(&app, "POST", "/json", json, full);
    assert_eq!(status(&ok), 200, "{ok}");
    assert_eq!(
        body(&ok),
        r#"Ada|36|7|0.5|true|ada@example.com|ABC123|{"k":[1,2]}|ab"#
    );
    assert!(custom_calls.load(Ordering::SeqCst) >= 1);

    // Every failing field is reported, with the custom message.
    let bad = r#"{"name":"A","age":200,"email":"nope","code":"abc","even":"abc"}"#;
    let rejected = send(&app, "POST", "/json", json, bad);
    assert_eq!(status(&rejected), 400, "{rejected}");
    assert!(body(&rejected).contains(r#""success":false"#), "{rejected}");
    for expected in [
        "name=",
        "age=value too large: maximum value is 150",
        "email=bad email",
        "code=",
        "even=",
    ] {
        assert!(
            rejected.contains(expected),
            "{expected} missing in {rejected}"
        );
    }
    let low = send(
        &app,
        "POST",
        "/json",
        json,
        r#"{"name":"Ada","age":-1,"email":"a@b.co","code":"ABC1","even":""}"#,
    );
    assert!(
        low.contains("age=value too small: minimum value is 0"),
        "{low}"
    );
    // Rules other than `required` are skipped for an absent field (and
    // for JSON null), which then has the zero value of its type.
    let calls_before = custom_calls.load(Ordering::SeqCst);
    let sparse = send(
        &app,
        "POST",
        "/json",
        json,
        r#"{"name":"Ada","age":36,"email":null}"#,
    );
    assert_eq!(status(&sparse), 200, "{sparse}");
    assert_eq!(body(&sparse), "Ada|36|0|0|false|||-|");
    assert_eq!(custom_calls.load(Ordering::SeqCst), calls_before);
    // A value that is sent is checked, the empty string included.
    let empty = send(
        &app,
        "POST",
        "/json",
        json,
        r#"{"name":"Ada","age":36,"email":""}"#,
    );
    assert_eq!(status(&empty), 400, "{empty}");
    assert!(empty.contains("email=bad email"), "{empty}");
    // A panic in a custom rule fails that rule only.
    let boom = send(
        &app,
        "POST",
        "/json",
        json,
        r#"{"name":"Ada","age":1,"email":"a@b.co","code":"ABC1","even":"boom"}"#,
    );
    assert_eq!(status(&boom), 400, "{boom}");
    assert!(boom.contains("even="), "{boom}");
    assert!(!boom.contains("name="), "{boom}");
    // Not an object, and a missing required field.
    assert_eq!(status(&send(&app, "POST", "/json", json, "[1]")), 400);
    assert_eq!(status(&send(&app, "POST", "/json", json, "{not json")), 400);

    let ok400 = send(&app, "POST", "/json400", json, full);
    assert_eq!((status(&ok400), body(&ok400)), (200, "Ada"));
    let bad400 = send(&app, "POST", "/json400", json, bad);
    assert_eq!(status(&bad400), 400);
    assert!(body(&bad400).contains(r#""errors""#), "{bad400}");

    let form = "Content-Type: application/x-www-form-urlencoded\r\n";
    let form_ok = send(
        &app,
        "POST",
        "/form",
        form,
        "name=Ada+L&age=36&email=ada%40example.com&code=ABC1&even=",
    );
    assert_eq!(
        (status(&form_ok), body(&form_ok)),
        (200, "Ada L|36"),
        "{form_ok}"
    );
    assert_eq!(status(&send(&app, "POST", "/form", form, "name=A")), 400);

    let query_ok = send(&app, "GET", "/query?page=3&q=a%20b", "", "");
    assert_eq!(
        (status(&query_ok), body(&query_ok)),
        (200, "3|a b"),
        "{query_ok}"
    );
    assert_eq!(status(&send(&app, "GET", "/query?q=x", "", "")), 400);
    assert_eq!(status(&send(&app, "GET", "/query?page=-1", "", "")), 400);
    let query400 = send(&app, "GET", "/query400?page=9", "", "");
    assert_eq!((status(&query400), body(&query400)), (200, "9"));
    assert_eq!(status(&send(&app, "GET", "/query400", "", "")), 400);

    // Schema construction failures.
    assert!(BindSchema::new(vec![BindField::int("")]).is_err());
    assert!(BindSchema::new(vec![BindField::string("s", 0)]).is_err());
    assert!(matches!(
        BindSchema::new(vec![BindField::int("a\0b")]),
        Err(Error::InteriorNul(_))
    ));
    assert!(matches!(
        BindSchema::new(vec![BindField::string("s", 4).pattern("a\0b")]),
        Err(Error::InteriorNul(_))
    ));
    let mut many = BindField::string("s", 4);
    for _ in 0..32 {
        many = many.required();
    }
    assert!(BindSchema::new(vec![many]).is_err());
}
