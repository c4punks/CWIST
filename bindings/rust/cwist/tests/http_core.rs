//! Work package 1 (HTTP core) against the real libcwist, through in-memory
//! dispatch and standalone objects: request and response accessors, header
//! iteration, query maps, cookies, multipart, bodies, HTML responses, the
//! JSON builder, sstring, streaming producers and buffered SSE.

use cwist::{
    cookie_decode, cookie_encode, format_http_date, parse_http_date, status_reason, App, Arena,
    ArenaResponse, Component, CookieOptions, Cookies, Element, Error, Headers, JsonBuilder, Method,
    Multipart, OwnedResponse, ParsedRequest, QueryMap, SString, SameSite, SseEvent, SseStream,
};
use std::cmp::Ordering;
use std::ffi::CStr;
use std::sync::atomic::{AtomicUsize, Ordering as AtomicOrdering};
use std::sync::{Arc, Mutex};

fn request(method: &str, target: &str, extra: &str, body: &[u8]) -> Vec<u8> {
    let mut raw = format!(
        "{method} {target} HTTP/1.1\r\nHost: localhost\r\n{extra}Content-Length: {}\r\n\r\n",
        body.len()
    )
    .into_bytes();
    raw.extend_from_slice(body);
    raw
}

fn dispatch(app: &App, raw: &[u8]) -> String {
    String::from_utf8_lossy(&app.dispatch(raw).expect("dispatch")).into_owned()
}

fn get(app: &App, target: &str, extra: &str) -> String {
    dispatch(app, &request("GET", target, extra, b""))
}

fn body(response: &str) -> &str {
    response.split_once("\r\n\r\n").map_or("", |(_, b)| b)
}

fn header<'a>(response: &'a str, name: &str) -> Option<&'a str> {
    let head = response.split_once("\r\n\r\n").map_or(response, |(h, _)| h);
    head.lines().skip(1).find_map(|line| {
        let (k, v) = line.split_once(':')?;
        k.eq_ignore_ascii_case(name).then(|| v.trim())
    })
}

struct DropCounter(Arc<AtomicUsize>);

impl Drop for DropCounter {
    fn drop(&mut self) {
        self.0.fetch_add(1, AtomicOrdering::SeqCst);
    }
}

impl AsRef<[u8]> for DropCounter {
    fn as_ref(&self) -> &[u8] {
        b"shared body"
    }
}

#[test]
fn request_accessors_cover_every_field() {
    let seen = Arc::new(Mutex::new(Vec::<String>::new()));
    let log = Arc::clone(&seen);
    let mut app = App::new().unwrap();
    app.post("/items/:id", move |req, res| {
        let mut out = log.lock().unwrap();
        out.push(format!("method={:?}", req.method()));
        out.push(format!("path={}", req.path().unwrap()));
        out.push(format!("version={}", req.version().unwrap()));
        out.push(format!("query={}", req.query_string().unwrap()));
        out.push(format!("id={}", req.param("id").unwrap()));
        out.push(format!("q={}", req.query("q").unwrap()));
        out.push(format!("x={}", req.header("x-test").unwrap()));
        out.push(format!("body={:?}", req.body()));
        out.push(format!("params={:?}", req.path_params().unwrap().pairs()));
        out.push(format!("qp={:?}", req.query_params().unwrap().pairs()));
        out.push(format!("ip={:?}", req.client_ip()));
        out.push(format!("stream={}", req.stream_id()));
        let mut names = Vec::new();
        let visited = req.for_each_header(|name, _| {
            names.push(String::from_utf8_lossy(name).into_owned());
            true
        });
        assert_eq!(visited, names.len());
        assert_eq!(req.headers().len(), names.len());
        // Stopping early visits exactly one header.
        assert_eq!(req.for_each_header(|_, _| false), 1);
        out.push(format!(
            "has_host={}",
            names.iter().any(|n| n.eq_ignore_ascii_case("host"))
        ));
        res.set_status(201);
    })
    .unwrap();
    let raw = request(
        "POST",
        "/items/7?q=a%20b&n=2",
        "X-Test: yes\r\n",
        b"bin\0ary",
    );
    let response = dispatch(&app, &raw);
    assert!(response.starts_with("HTTP/1.1 201"), "{response}");
    let out = seen.lock().unwrap();
    assert_eq!(
        *out,
        [
            "method=Post",
            "path=/items/7",
            "version=HTTP/1.1",
            "query=q=a%20b&n=2",
            "id=7",
            "q=a b",
            "x=yes",
            "body=[98, 105, 110, 0, 97, 114, 121]",
            "params=[(\"id\", \"7\")]",
            "qp=[(\"n\", \"2\"), (\"q\", \"a b\")]",
            "ip=None",
            "stream=0",
            "has_host=true",
        ]
    );
}

#[test]
fn a_panicking_header_visitor_stops_the_iteration_and_is_contained() {
    let req =
        ParsedRequest::parse(b"GET / HTTP/1.1\r\nHost: a\r\nX-A: 1\r\nX-B: 2\r\n\r\n").unwrap();
    let visited = req.for_each_header(|_, _| panic!("visitor"));
    assert_eq!(visited, 1);
    assert_eq!(req.headers().len(), 3);
}

#[test]
fn parsed_requests_own_their_data() {
    let req =
        ParsedRequest::parse(b"PUT /a/b?x=1 HTTP/1.1\r\nHost: h\r\nContent-Length: 2\r\n\r\nhi")
            .unwrap();
    assert_eq!(req.method(), Method::Put);
    assert_eq!(req.path(), Some("/a/b"));
    assert_eq!(req.query("x"), Some("1"));
    assert_eq!(req.body(), b"hi");
    assert!(req.keep_alive());
    let owned = req.to_owned();
    drop(req);
    assert_eq!(owned.header("host"), Some("h"));

    let c = CStr::from_bytes_with_nul(b"GET /c HTTP/1.1\r\nHost: h\r\n\r\n\0").unwrap();
    assert_eq!(ParsedRequest::parse_cstr(c).unwrap().path(), Some("/c"));
    assert!(ParsedRequest::parse(b"not http").is_none());

    let empty = ParsedRequest::new().unwrap();
    assert_eq!(empty.body(), b"");
    assert_eq!(empty.header("x"), None);
    assert!(empty.query_params().map_or(true, |m| m.pairs().is_empty()));
}

#[test]
fn methods_status_reasons_and_dates() {
    assert_eq!(Method::Get.as_str(), "GET");
    assert_eq!(Method::parse("DELETE"), Method::Delete);
    assert_eq!(Method::parse("delete"), Method::Unknown);
    assert_eq!(
        Method::parse_cstr(CStr::from_bytes_with_nul(b"PATCH\0").unwrap()),
        Method::Patch
    );
    assert_eq!(status_reason(404), Some("Not Found"));
    assert_eq!(status_reason(799), None);
    let text = format_http_date(784_111_777);
    assert_eq!(text, "Sun, 06 Nov 1994 08:49:37 GMT");
    assert_eq!(parse_http_date(&text), Some(784_111_777));
    assert_eq!(parse_http_date("yesterday"), None);
    assert_eq!(parse_http_date("a\0b"), None);
}

#[test]
fn response_accessors_headers_and_bodies() {
    let mut res = OwnedResponse::new().unwrap();
    assert_eq!(res.status(), 200);
    res.set_status(418);
    assert_eq!(res.status(), 418);
    res.set_body(b"a\0b").unwrap();
    assert_eq!(res.body(), b"a\0b");
    res.add_header("X-One", "1").unwrap();
    res.add_header_in_arena("X-Two", "2").unwrap();
    res.add_header("X-One", "again").unwrap();
    assert!(res.header("x-two") == Some("2"));
    assert_eq!(res.add_header("Bad", "a\r\nb"), Err(Error::Header));
    assert_eq!(res.add_header_in_arena("Bad", "a\r\nb"), Err(Error::Header));
    assert_eq!(
        res.add_header("a\0", "b"),
        Err(Error::InteriorNul("header name"))
    );
    assert_eq!(res.remove_header("X-One").unwrap(), 2);
    assert_eq!(res.header("X-One"), None);
    res.set_alt_svc("h3=\":443\"; ma=60").unwrap();
    res.add_security_headers().unwrap();
    res.add_hsts().unwrap();
    assert!(res.header("X-Frame-Options").is_some());
    assert!(res.header("Strict-Transport-Security").is_some());

    let wire = String::from_utf8_lossy(&res.serialize().unwrap()).into_owned();
    assert!(wire.starts_with("HTTP/1.1 418"), "{wire}");
    assert_eq!(header(&wire, "X-Two"), Some("2"));
    assert_eq!(header(&wire, "Alt-Svc"), Some("h3=\":443\"; ma=60"));
    assert!(wire.ends_with("a\0b"));
    let head = res.serialize_head().unwrap();
    assert!(head.starts_with(b"HTTP/1.1 418"));
    assert!(head.ends_with(b"\r\n\r\n"));
    let text = res.stringify().unwrap();
    assert!(text.starts_with(b"HTTP/1.1 418"));
}

#[test]
fn zero_copy_bodies_are_released_exactly_once() {
    let drops = Arc::new(AtomicUsize::new(0));
    let mut res = OwnedResponse::new().unwrap();
    res.set_body_static(b"static body").unwrap();
    assert_eq!(res.body(), b"static body");
    res.set_body_shared(DropCounter(Arc::clone(&drops)))
        .unwrap();
    assert_eq!(res.body(), b"shared body");
    assert_eq!(drops.load(AtomicOrdering::SeqCst), 0);
    // Replacing the body runs the cleanup hook.
    res.set_body("copied").unwrap();
    assert_eq!(drops.load(AtomicOrdering::SeqCst), 1);
    assert_eq!(res.body(), b"copied");
    // Destroying the response runs it for a body still attached.
    res.set_body_shared(DropCounter(Arc::clone(&drops)))
        .unwrap();
    drop(res);
    assert_eq!(drops.load(AtomicOrdering::SeqCst), 2);

    // Through a dispatch: the body is sent, then released once.
    let drops2 = Arc::new(AtomicUsize::new(0));
    let handed = Arc::clone(&drops2);
    let mut app = App::new().unwrap();
    app.get("/shared", move |_, res| {
        res.set_body_shared(DropCounter(Arc::clone(&handed)))
            .unwrap();
    })
    .unwrap();
    assert_eq!(body(&get(&app, "/shared", "")), "shared body");
    assert_eq!(drops2.load(AtomicOrdering::SeqCst), 1);
}

#[test]
fn arena_responses_and_arena_query_maps() {
    let arena = Arena::new(0).unwrap();
    let mut res = ArenaResponse::new(&arena).unwrap();
    res.set_status(202);
    res.add_header_in_arena("X-Arena", "yes").unwrap();
    res.set_body("in arena").unwrap();
    let wire = String::from_utf8(res.serialize().unwrap()).unwrap();
    assert!(wire.starts_with("HTTP/1.1 202"));
    assert_eq!(header(&wire, "X-Arena"), Some("yes"));

    let mut map = QueryMap::new_in(&arena).unwrap();
    map.set("k", "v").unwrap();
    assert_eq!(map.get("k"), Some("v"));
    drop(map);
    drop(res);
}

#[test]
fn standalone_header_lists() {
    let mut h = Headers::new();
    h.add("Content-Type", "text/plain").unwrap();
    h.add("X-A", "1").unwrap();
    assert_eq!(h.get("content-type"), Some("text/plain"));
    assert_eq!(h.add("X", "a\nb"), Err(Error::Header));
    assert_eq!(h.remove("x-a").unwrap(), 1);
    assert_eq!(h.get("X-A"), None);
    assert_eq!(Headers::default().get("none"), None);
}

#[test]
fn query_maps_parse_set_delete_and_iterate() {
    let mut map = QueryMap::parse("a=1&b=two%20words&c=").unwrap();
    assert_eq!(map.get("a"), Some("1"));
    assert_eq!(map.get("b"), Some("two words"));
    assert_eq!(map.get("missing"), None);
    map.set("d", "4").unwrap();
    map.delete("a").unwrap();
    assert_eq!(map.get("a"), None);
    let mut count = 0;
    map.for_each(|_, _| count += 1);
    assert_eq!(count, 3);
    assert_eq!(map.pairs()[0], ("b".to_owned(), "two words".to_owned()));
    map.parse_lenient("e=5").unwrap();
    assert_eq!(map.get("e"), Some("5"));
    map.clear();
    assert!(map.pairs().is_empty());

    assert!(QueryMap::parse("a=%00").is_err());
    assert_eq!(map.set("k\0", "v"), Err(Error::InteriorNul("query key")));
    // A panicking visitor is contained per entry.
    let map = QueryMap::parse("x=1&y=2").unwrap();
    map.for_each(|_, _| panic!("visitor"));
    assert_eq!(map.get("x"), Some("1"));
}

#[test]
fn cookies_round_trip() {
    let cookies = Cookies::parse("sid=abc%20def; theme=dark; sid=second").unwrap();
    assert_eq!(cookies.get("sid"), Some("abc def"));
    assert_eq!(cookies.get("theme"), Some("dark"));
    assert_eq!(cookies.get("none"), None);
    assert_eq!(cookies.pairs().len(), 2);

    let encoded = cookie_encode("a b;c").unwrap();
    assert!(
        !encoded.contains(' ') && !encoded.contains(';'),
        "{encoded}"
    );
    assert_eq!(cookie_decode(&encoded).unwrap(), b"a b;c");
    assert_eq!(cookie_decode("bad%00"), None);
    assert!(cookie_encode("a\0b").is_err());

    let mut app = App::new().unwrap();
    app.get("/login", |req, res| {
        let seen = req
            .cookies()
            .unwrap()
            .get("sid")
            .unwrap_or("none")
            .to_owned();
        let opts = CookieOptions {
            path: Some("/".into()),
            domain: Some("example.test".into()),
            max_age_seconds: Some(60),
            http_only: true,
            secure: true,
            same_site: Some(SameSite::Lax),
        };
        res.set_cookie("sid", "new value", &opts).unwrap();
        res.delete_cookie("old").unwrap();
        res.delete_cookie_with("scoped", &opts).unwrap();
        assert_eq!(
            res.set_cookie("a\0", "v", &CookieOptions::default()),
            Err(Error::InteriorNul("cookie name"))
        );
        res.set_body(seen).unwrap();
    })
    .unwrap();
    let response = get(&app, "/login", "Cookie: sid=s1\r\n");
    assert_eq!(body(&response), "s1");
    let set: Vec<&str> = response
        .lines()
        .filter(|l| l.to_ascii_lowercase().starts_with("set-cookie:"))
        .collect();
    assert_eq!(set.len(), 3, "{response}");
    let sid = set.iter().find(|l| l.contains("sid=")).unwrap();
    for part in [
        "sid=new%20value",
        "Path=/",
        "Domain=example.test",
        "Max-Age=60",
        "HttpOnly",
        "Secure",
        "SameSite=Lax",
    ] {
        assert!(sid.contains(part), "{sid} lacks {part}");
    }
    assert!(
        set.iter()
            .any(|l| l.contains("old=") && l.contains("Max-Age=0")),
        "{set:?}"
    );
    assert!(set
        .iter()
        .any(|l| l.contains("scoped=") && l.contains("Domain=example.test")));
    assert_eq!(body(&get(&app, "/login", "")), "none");
}

#[test]
fn multipart_bodies() {
    assert_eq!(
        Multipart::boundary("multipart/form-data; boundary=XyZ").as_deref(),
        Some("XyZ")
    );
    assert_eq!(Multipart::boundary("text/plain"), None);
    let raw = b"--XyZ\r\nContent-Disposition: form-data; name=\"title\"\r\n\r\nhello\r\n\
--XyZ\r\nContent-Disposition: form-data; name=\"file\"; filename=\"a.bin\"\r\n\
Content-Type: application/octet-stream\r\n\r\n\x00\x01\x02\r\n--XyZ--\r\n";
    let parsed = Multipart::parse(raw, "XyZ").unwrap();
    let fields: Vec<_> = parsed.fields().collect();
    assert_eq!(fields.len(), 2);
    let title = fields.iter().find(|f| f.name() == Some("title")).unwrap();
    assert_eq!(title.data(), b"hello");
    assert_eq!(title.filename(), None);
    assert_eq!(title.content_type(), None);
    let file = fields.iter().find(|f| f.name() == Some("file")).unwrap();
    assert_eq!(file.filename(), Some("a.bin"));
    assert_eq!(file.content_type(), Some("application/octet-stream"));
    assert_eq!(file.data(), b"\x00\x01\x02");
    assert!(Multipart::parse(b"garbage", "XyZ").map_or(true, |m| m.fields().count() == 0));
    assert!(Multipart::parse(raw, "a\0b").is_none());

    let mut app = App::new().unwrap();
    app.post("/upload", |req, res| {
        let n = req.multipart().map_or(0, |m| m.fields().count());
        res.set_body(n.to_string()).unwrap();
    })
    .unwrap();
    let response = dispatch(
        &app,
        &request(
            "POST",
            "/upload",
            "Content-Type: multipart/form-data; boundary=XyZ\r\n",
            raw,
        ),
    );
    assert_eq!(body(&response), "2");
    assert_eq!(
        body(&dispatch(&app, &request("POST", "/upload", "", b"x"))),
        "0"
    );
}

#[test]
fn json_builder_writes_nested_documents() {
    let mut jb = JsonBuilder::new().unwrap();
    assert_eq!(jb.as_str().unwrap_or(""), "");
    jb.begin_object();
    jb.add_string(Some("msg"), "say \"hi\"\n").unwrap();
    jb.add_int(Some("n"), -3).unwrap();
    jb.add_bool(Some("ok"), true).unwrap();
    jb.add_null(Some("none")).unwrap();
    jb.begin_object_key("user").unwrap();
    jb.add_string(Some("name"), "alice").unwrap();
    jb.end_object();
    jb.begin_array(Some("list")).unwrap();
    jb.add_int(None, 1).unwrap();
    jb.add_string(None, "two").unwrap();
    jb.begin_object();
    jb.end_object();
    jb.end_array();
    jb.end_object();
    assert_eq!(
        jb.as_str(),
        Some(
            r#"{"msg":"say \"hi\"\n","n":-3,"ok":true,"none":null,"user":{"name":"alice"},"list":[1,"two",{}]}"#
        )
    );
    assert_eq!(
        jb.add_string(Some("k\0"), "v"),
        Err(Error::InteriorNul("JSON key"))
    );
    let mut top = JsonBuilder::new().unwrap();
    top.begin_array(None).unwrap();
    top.end_array();
    assert_eq!(top.as_str(), Some("[]"));
}

#[test]
fn sstring_full_surface() {
    let mut s = SString::new().unwrap();
    assert!(s.is_empty());
    s.assign_cstr("  hello ").unwrap();
    s.append_cstr("world  ").unwrap();
    assert_eq!(s.as_str(), Some("  hello world  "));
    s.ltrim().unwrap();
    assert_eq!(s.as_str(), Some("hello world  "));
    s.rtrim().unwrap();
    assert_eq!(s.as_str(), Some("hello world"));
    s.assign("\t x \n").unwrap();
    s.trim().unwrap();
    assert_eq!(s.as_str(), Some("x"));
    assert_eq!(s.len(), 1);

    s.assign("abcdef").unwrap();
    assert_eq!(s.compare("abcdef").unwrap(), Ordering::Equal);
    assert_eq!(s.compare("abd").unwrap(), Ordering::Less);
    assert!(s.compare("a\0").is_err());
    assert_eq!(s.substr(2, 3).unwrap().as_str(), Some("cde"));
    assert_eq!(s.substr(4, 100).unwrap().as_str(), Some("ef"));
    assert_eq!(s.substr(6, 1).unwrap().as_str(), Some(""));
    assert!(s.substr(7, 1).is_none());
    assert_eq!(s.suffix_from(3).unwrap(), b"def");
    assert!(s.suffix_from(6).is_none());
    assert_eq!(s.to_c_bytes().unwrap(), b"abcdef");
    assert!(SString::new().unwrap().to_c_bytes().is_none());

    let mut other = SString::new().unwrap();
    other.copy_from(&s).unwrap();
    assert_eq!(other.compare_sstring(&s), Ordering::Equal);
    other.append_sstring(&s).unwrap();
    assert_eq!(other.as_str(), Some("abcdefabcdef"));
    assert_eq!(other.compare_sstring(&s), Ordering::Greater);

    let mut html = SString::new().unwrap();
    html.append_escaped("<a href=\"x\">&</a>").unwrap();
    assert_eq!(
        html.as_str(),
        Some("&lt;a href=&quot;x&quot;&gt;&amp;&lt;/a&gt;")
    );
    let mut tag = SString::new().unwrap();
    tag.assign("<b>").unwrap();
    html.assign("").unwrap();
    html.append_sstring_escaped(&tag).unwrap();
    assert_eq!(html.as_str(), Some("&lt;b&gt;"));

    // Capacity changes keep the contents; truncation needs the flag.
    s.resize(64, false).unwrap();
    assert_eq!(s.as_str(), Some("abcdef"));
    assert!(s.resize(2, false).is_err());
    s.resize(2, true).unwrap();
    assert_eq!(s.as_str(), Some("ab"));

    assert_eq!(s.append_cstr("a\0b"), Err(Error::InteriorNul("string")));
}

#[test]
fn sstring_storage_forms() {
    let mut inline = SString::new_inline();
    inline.assign("inline").unwrap();
    let mut tag = SString::new().unwrap();
    tag.assign("<i>").unwrap();
    inline.append_hooked(&tag).unwrap();
    assert_eq!(inline.as_str(), Some("inline<i>"));

    let mut escaped = SString::new_escaped();
    escaped.append_hooked(&tag).unwrap();
    assert_eq!(escaped.as_str(), Some("&lt;i&gt;"));

    let mut borrowed =
        SString::borrowed(CStr::from_bytes_with_nul(b"static text\0").unwrap()).unwrap();
    assert_eq!(borrowed.as_str(), Some("static text"));
    // The first mutation detaches from the borrowed buffer.
    borrowed.append("!").unwrap();
    assert_eq!(borrowed.as_str(), Some("static text!"));

    let mut adopted = SString::adopted(b"bin\0ary").unwrap();
    assert_eq!(adopted.as_bytes(), b"bin\0ary");
    adopted.append("+").unwrap();
    assert_eq!(adopted.as_bytes(), b"bin\0ary+");

    let mut region = SString::adopted_region(16, b"payload").unwrap();
    assert_eq!(region.as_str(), Some("payload"));
    region.append(" grows").unwrap();
    assert_eq!(region.as_str(), Some("payload grows"));
}

fn page(title: &str) -> Element {
    let mut p = Element::new("p").unwrap();
    p.set_id("main").unwrap();
    p.add_class("lead").unwrap();
    p.add_attr("data-x", "1 & 2").unwrap();
    p.set_text(title).unwrap();
    p
}

#[test]
fn elements_render_escaped_html() {
    let mut div = Element::new("div").unwrap();
    div.add_child(page("a < b"));
    let mut br = Element::new("br").unwrap();
    br.set_text("ignored").unwrap();
    div.add_child(br);
    let html = div.render().unwrap();
    assert!(
        html.starts_with("<div>") && html.ends_with("</div>"),
        "{html}"
    );
    assert!(html.contains("a &lt; b"), "{html}");
    assert!(
        html.contains("id=\"main\"") && html.contains("class=\"lead\""),
        "{html}"
    );
    assert!(html.contains("1 &amp; 2"), "{html}");
    assert!(html.contains("<br") && !html.contains("</br>") && !html.contains("ignored"));
    assert!(matches!(Element::new("a\0"), Err(Error::InteriorNul(_))));
}

#[test]
fn components_render_with_props_and_children() {
    let drops = Arc::new(AtomicUsize::new(0));
    let guard = DropCounter(Arc::clone(&drops));
    let card: Component<String> = Component::new("card", move |title: &String, children| {
        let _keep = &guard;
        let mut root = Element::new("section").unwrap();
        let mut h = Element::new("h2").unwrap();
        h.set_text(title).unwrap();
        root.add_child(h);
        for child in children {
            root.add_child(child);
        }
        Some(root)
    })
    .unwrap();
    assert_eq!(card.name(), Some("card"));
    let el = card
        .instantiate(&"Title".to_owned(), vec![page("one"), page("two")])
        .unwrap();
    let html = el.render().unwrap();
    assert!(html.starts_with("<section><h2>Title</h2><p"), "{html}");
    assert_eq!(html.matches("<p ").count(), 2);
    assert!(card.instantiate(&"Empty".to_owned(), Vec::new()).is_some());
    drop(card);
    assert_eq!(drops.load(AtomicOrdering::SeqCst), 1);

    // A failing or panicking render reports None and releases the children.
    let failing: Component<()> = Component::new("failing", |_, _| None).unwrap();
    assert!(failing.instantiate(&(), vec![page("x")]).is_none());
    let panicking: Component<()> = Component::new("panicking", |_, _| panic!("render")).unwrap();
    assert!(panicking.instantiate(&(), vec![page("x")]).is_none());
    assert!(Component::<()>::new("", |_, _| None).is_err());
}

#[test]
fn html_responses_switch_between_page_and_fragment() {
    let mut app = App::new().unwrap();
    app.get("/view", |req, res| {
        let layout: Component<&str> = Component::new("layout", |title: &&str, children| {
            let mut html = Element::new("html").unwrap();
            html.add_attr("data-title", title).unwrap();
            for c in children {
                html.add_child(c);
            }
            Some(html)
        })
        .unwrap();
        res.set_view(req, page("content"), Some((&layout, &"T")))
            .unwrap();
        let mut oob = Element::new("span").unwrap();
        oob.set_id("counter").unwrap();
        oob.set_text("3").unwrap();
        res.add_oob(req, oob).unwrap();
        // An out-of-band element needs an id.
        assert!(res.add_oob(req, Element::new("span").unwrap()).is_err());
        let _ = (req.wants_fragment(), req.fragment_target());
    })
    .unwrap();
    app.get("/plain", |req, res| {
        res.set_view::<()>(req, page("bare"), None).unwrap();
    })
    .unwrap();
    app.get("/html", |_, res| res.set_html(page("doc"), true).unwrap())
        .unwrap();
    app.get("/frag", |req, res| {
        let target = req.fragment_target().unwrap_or("-").to_owned();
        let mut p = page("frag");
        p.add_attr("data-target", &target).unwrap();
        res.set_html(p, false).unwrap();
    })
    .unwrap();
    app.post("/go", |req, res| res.html_redirect(req, "/next").unwrap())
        .unwrap();
    app.get("/bad-redirect", |req, res| {
        let failed = res.html_redirect(req, "/a\r\nX: y").is_err();
        res.set_body(failed.to_string()).unwrap();
    })
    .unwrap();

    let full = get(&app, "/view", "");
    assert!(
        body(&full).starts_with("<!DOCTYPE html><html data-title=\"T\">"),
        "{full}"
    );
    assert!(!body(&full).contains("counter"));
    assert!(header(&full, "Vary").unwrap().contains("HX-Request"));
    assert!(header(&full, "Content-Type")
        .unwrap()
        .starts_with("text/html"));

    let frag = get(&app, "/view", "HX-Request: true\r\nHX-Target: main\r\n");
    assert!(body(&frag).starts_with("<p "), "{frag}");
    assert!(body(&frag).contains("hx-swap-oob=\"true\""), "{frag}");

    assert!(body(&get(&app, "/plain", "")).starts_with("<!DOCTYPE html><p "));
    assert!(body(&get(&app, "/html", "")).starts_with("<!DOCTYPE html><p "));
    let turbo = get(&app, "/frag", "Turbo-Frame: panel\r\n");
    assert!(body(&turbo).contains("data-target=\"panel\""), "{turbo}");

    let plain = dispatch(&app, &request("POST", "/go", "", b""));
    assert!(plain.starts_with("HTTP/1.1 303"), "{plain}");
    assert_eq!(header(&plain, "Location"), Some("/next"));
    let htmx = dispatch(&app, &request("POST", "/go", "HX-Request: true\r\n", b""));
    assert!(htmx.starts_with("HTTP/1.1 200"), "{htmx}");
    assert_eq!(header(&htmx, "HX-Redirect"), Some("/next"));
    assert_eq!(body(&get(&app, "/bad-redirect", "")), "true");
}

#[test]
fn streaming_producers_buffer_chunks_in_memory_dispatch() {
    let mut app = App::new().unwrap();
    app.get("/stream", |_, res| {
        assert!(res.stream_write(b"early").is_err());
        res.set_body("discarded").unwrap();
        res.stream_begin().unwrap();
        res.stream_write(b"one,").unwrap();
        res.stream_write(b"two").unwrap();
        res.stream_end().unwrap();
        assert!(res.stream_write(b"late").is_err());
    })
    .unwrap();
    app.get("/implicit-end", |_, res| {
        res.stream_begin().unwrap();
        res.stream_write(b"abc").unwrap();
    })
    .unwrap();
    let response = get(&app, "/stream", "");
    assert_eq!(header(&response, "Transfer-Encoding"), Some("chunked"));
    assert_eq!(body(&response), "4\r\none,\r\n3\r\ntwo\r\n0\r\n\r\n");
    assert_eq!(
        body(&get(&app, "/implicit-end", "")),
        "3\r\nabc\r\n0\r\n\r\n"
    );
}

#[test]
fn buffered_sse_events() {
    let mut app = App::new().unwrap();
    app.get("/events", |req, res| {
        // In-memory dispatch has no socket to hand to a live stream.
        assert!(SseStream::open(req).is_none());
        res.sse_init().unwrap();
        res.sse_comment("hello").unwrap();
        res.sse_event(&SseEvent::data("plain")).unwrap();
        res.sse_event(&SseEvent::named("tick", "line1\nline2"))
            .unwrap();
        res.sse_send(Some("full"), Some("7"), Some(1500), "x")
            .unwrap();
        assert_eq!(
            res.sse_comment("a\0"),
            Err(Error::InteriorNul("SSE comment"))
        );
        assert!(res
            .sse_event(&SseEvent {
                retry_ms: Some(u32::MAX),
                ..SseEvent::default()
            })
            .is_err());
    })
    .unwrap();
    let response = get(&app, "/events", "");
    assert!(header(&response, "Content-Type")
        .unwrap()
        .starts_with("text/event-stream"));
    assert_eq!(header(&response, "Cache-Control"), Some("no-cache"));
    assert_eq!(
        body(&response),
        ": hello\n\ndata: plain\n\nevent: tick\ndata: line1\ndata: line2\n\n\
id: 7\nevent: full\nretry: 1500\ndata: x\n\n"
    );
}

#[test]
fn send_file_reports_the_size_and_missing_files() {
    let dir = std::env::temp_dir().join(format!("cwist-rs-http-core-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    let path = dir.join("hello.txt");
    std::fs::write(&path, b"file body").unwrap();
    let mut res = OwnedResponse::new().unwrap();
    assert_eq!(res.send_file(path.to_str().unwrap(), None).unwrap(), 9);
    assert!(res
        .header("Content-Type")
        .unwrap()
        .starts_with("text/plain"));
    let mut hinted = OwnedResponse::new().unwrap();
    hinted
        .send_file(path.to_str().unwrap(), Some("application/x-test"))
        .unwrap();
    assert_eq!(hinted.header("Content-Type"), Some("application/x-test"));
    let mut missing = OwnedResponse::new().unwrap();
    assert!(missing
        .send_file(dir.join("absent").to_str().unwrap(), None)
        .is_err());
    std::fs::remove_dir_all(&dir).unwrap();
}
