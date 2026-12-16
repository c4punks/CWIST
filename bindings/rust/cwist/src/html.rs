//! HTML element builder, components, and the HTML page/fragment response
//! helpers.

use crate::http::c_str;
use crate::support::{cstr, rc, take_sstring};
use crate::{Error, Request, Response};
use cwist_sys as sys;
use std::ffi::c_void;
use std::panic::{self, AssertUnwindSafe};
use std::ptr::{self, NonNull};

/// One HTML element and its subtree, destroyed on drop.
///
/// Attribute values and text are HTML-escaped when rendered (text inside
/// `<script>` and `<style>` is emitted as is, with closing tags defused).
/// A child added with [`Element::add_child`] is owned by its parent.
/// Neither `Send` nor `Sync`.
pub struct Element {
    raw: NonNull<sys::cwist_html_element_t>,
}

impl Element {
    /// Creates an element with the given tag name.
    pub fn new(tag: &str) -> Result<Element, Error> {
        let tag = cstr(tag, "tag name")?;
        // SAFETY: tag is a valid C string, copied by CWIST.
        NonNull::new(unsafe { sys::cwist_html_element_create(tag.as_ptr()) })
            .map(|raw| Element { raw })
            .ok_or(Error::Call("cwist_html_element_create"))
    }

    /// Takes ownership of an element CWIST handed to the caller.
    ///
    /// # Safety
    /// `raw` is NULL or a live element tree nothing else owns.
    pub(crate) unsafe fn from_raw(raw: *mut sys::cwist_html_element_t) -> Option<Element> {
        NonNull::new(raw).map(|raw| Element { raw })
    }

    /// Gives the element to a C call that consumes it.
    pub(crate) fn into_raw(self) -> *mut sys::cwist_html_element_t {
        let raw = self.raw.as_ptr();
        std::mem::forget(self);
        raw
    }

    /// Sets attribute `key` to `value`.
    pub fn add_attr(&mut self, key: &str, value: &str) -> Result<(), Error> {
        let key = cstr(key, "attribute name")?;
        let value = cstr(value, "attribute value")?;
        // SAFETY: the element is live; both strings are copied.
        unsafe {
            sys::cwist_html_element_add_attr(self.raw.as_ptr(), key.as_ptr(), value.as_ptr())
        };
        Ok(())
    }

    /// Sets the `id` attribute.
    pub fn set_id(&mut self, id: &str) -> Result<(), Error> {
        let id = cstr(id, "element id")?;
        // SAFETY: the element is live; the id is copied.
        unsafe { sys::cwist_html_element_set_id(self.raw.as_ptr(), id.as_ptr()) };
        Ok(())
    }

    /// Adds a CSS class to the `class` attribute.
    pub fn add_class(&mut self, class_name: &str) -> Result<(), Error> {
        let class_name = cstr(class_name, "class name")?;
        // SAFETY: the element is live; the name is copied.
        unsafe { sys::cwist_html_element_add_class(self.raw.as_ptr(), class_name.as_ptr()) };
        Ok(())
    }

    /// Sets the element's text content.
    pub fn set_text(&mut self, text: &str) -> Result<(), Error> {
        let text = cstr(text, "element text")?;
        // SAFETY: the element is live; the text is copied.
        unsafe { sys::cwist_html_element_set_text(self.raw.as_ptr(), text.as_ptr()) };
        Ok(())
    }

    /// Appends `child`, which the element owns from here.
    pub fn add_child(&mut self, child: Element) {
        // SAFETY: both elements are live and distinct (child is moved in, so
        // it cannot be this element or already have a parent in safe code);
        // ownership of child passes to the parent.
        unsafe { sys::cwist_html_element_add_child(self.raw.as_ptr(), child.into_raw()) };
    }

    /// Renders the tree as HTML text.
    pub fn render(&self) -> Result<String, Error> {
        // SAFETY: the element is live; the result is a new sstring we own.
        let html = unsafe { take_sstring(sys::cwist_html_render(self.raw.as_ptr())) }
            .ok_or(Error::Call("cwist_html_render"))?;
        String::from_utf8(html).map_err(|_| Error::Utf8)
    }
}

impl Drop for Element {
    fn drop(&mut self) {
        // SAFETY: the tree is live and owned by this value.
        unsafe { sys::cwist_html_element_destroy(self.raw.as_ptr()) };
    }
}

type RenderFn<P> = dyn Fn(&P, Vec<Element>) -> Option<Element>;

/// What the render trampoline receives as the C `props` pointer: the Rust
/// render closure and the caller's props, both borrowed for one call.
struct RenderCall<'a, P> {
    render: &'a RenderFn<P>,
    props: &'a P,
}

/// A reusable render unit: a name plus a render closure that turns props
/// `P` and child elements into one root element.
///
/// The closure owns the children it is given; returning `None` reports a
/// failed render, and whatever it did not attach is dropped. A panic in the
/// closure is caught at the C boundary and reported as a failed render.
/// The closure lives in this value, not in C, and the component is
/// destroyed on drop. Neither `Send` nor `Sync`.
pub struct Component<P = ()> {
    raw: NonNull<sys::cwist_html_component_t>,
    render: Box<RenderFn<P>>,
}

impl<P> Component<P> {
    /// Creates a component. `name` must not be empty.
    pub fn new<F>(name: &str, render: F) -> Result<Component<P>, Error>
    where
        F: Fn(&P, Vec<Element>) -> Option<Element> + 'static,
    {
        let name = cstr(name, "component name")?;
        // SAFETY: name is a valid C string, copied by CWIST; the trampoline
        // is a plain function that reads its state from `props`.
        let raw =
            unsafe { sys::cwist_html_component_create(name.as_ptr(), Some(render_tramp::<P>)) };
        NonNull::new(raw)
            .map(|raw| Component {
                raw,
                render: Box::new(render),
            })
            .ok_or(Error::Call("cwist_html_component_create"))
    }

    /// The name the component was created with.
    pub fn name(&self) -> Option<&str> {
        // SAFETY: the component is live and owns the string.
        unsafe { c_str(sys::cwist_html_component_name(self.raw.as_ptr())) }
    }

    /// Renders one instance with `props` and `children`. `None` when the
    /// render closure failed.
    pub fn instantiate(&self, props: &P, children: Vec<Element>) -> Option<Element> {
        let call = RenderCall {
            render: &*self.render,
            props,
        };
        let mut raw: Vec<*mut sys::cwist_html_element_t> =
            children.into_iter().map(Element::into_raw).collect();
        // SAFETY: the component is live; `call` outlives the call and is
        // what render_tramp::<P> expects as props; every child pointer is
        // an element whose ownership passes to the render function.
        unsafe {
            Element::from_raw(sys::cwist_html_component_instantiate(
                self.raw.as_ptr(),
                (&call as *const RenderCall<'_, P>).cast(),
                if raw.is_empty() {
                    ptr::null_mut()
                } else {
                    raw.as_mut_ptr()
                },
                raw.len(),
            ))
        }
    }
}

impl<P> Drop for Component<P> {
    fn drop(&mut self) {
        // SAFETY: the component is live and owned by this value; elements
        // it produced are unaffected.
        unsafe { sys::cwist_html_component_destroy(self.raw.as_ptr()) };
    }
}

/// The C render callback of every [`Component<P>`].
unsafe extern "C" fn render_tramp<P>(
    props: *const c_void,
    children: *mut *mut sys::cwist_html_element_t,
    child_count: usize,
) -> *mut sys::cwist_html_element_t {
    let rendered = panic::catch_unwind(AssertUnwindSafe(|| {
        // The children are owned from here, so they are released on every
        // path, an unwinding one included.
        let mut owned = Vec::with_capacity(child_count);
        for i in 0..child_count {
            // SAFETY: CWIST passes child_count entries; each is NULL or an
            // element this callback owns.
            if let Some(el) = unsafe { Element::from_raw(*children.add(i)) } {
                owned.push(el);
            }
        }
        // SAFETY: props is the RenderCall that instantiate/set_view built
        // for this component type and keeps alive across the call. It is
        // NULL only if C code instantiated the component on its own.
        let call = unsafe { props.cast::<RenderCall<'_, P>>().as_ref() }?;
        (call.render)(call.props, owned)
    }));
    match rendered {
        Ok(Some(root)) => root.into_raw(),
        Ok(None) => ptr::null_mut(),
        Err(payload) => {
            std::mem::forget(payload);
            ptr::null_mut()
        }
    }
}

impl Response<'_> {
    /// Renders `root` into the body as HTML and sets
    /// `Content-Type: text/html; charset=utf-8`. With `document` the body
    /// starts with `<!DOCTYPE html>`. The status code is left alone.
    pub fn set_html(&mut self, root: Element, document: bool) -> Result<(), Error> {
        let res = self.live()?;
        // SAFETY: the response is live; CWIST consumes root on every path.
        rc(
            unsafe { sys::cwist_http_response_set_html(res, root.into_raw(), document) },
            "cwist_http_response_set_html",
        )
    }

    /// Answers with `content` alone for a fragment request, and with a full
    /// document otherwise: `content` wrapped by `layout` (which receives it
    /// as its single child, with the given props) or `content` itself. Both
    /// answers carry the `Vary` header that keeps caches from mixing them.
    pub fn set_view<P>(
        &mut self,
        req: &Request<'_>,
        content: Element,
        layout: Option<(&Component<P>, &P)>,
    ) -> Result<(), Error> {
        let res = self.live()?;
        let call = layout.map(|(component, props)| {
            (
                component.raw.as_ptr(),
                RenderCall {
                    render: &*component.render,
                    props,
                },
            )
        });
        let (layout_raw, props_raw) = match &call {
            Some((raw, call)) => (*raw, (call as *const RenderCall<'_, P>).cast::<c_void>()),
            None => (ptr::null_mut(), ptr::null()),
        };
        // SAFETY: request and response are live; CWIST consumes content on
        // every path; `call` outlives the call and matches render_tramp::<P>.
        rc(
            unsafe {
                sys::cwist_http_response_set_view(
                    req.raw().as_ptr(),
                    res,
                    content.into_raw(),
                    layout_raw,
                    props_raw,
                )
            },
            "cwist_http_response_set_view",
        )
    }

    /// Appends an out-of-band element (`hx-swap-oob`) to a fragment
    /// response; for a full-page request it is dropped. `el` must carry a
    /// non-empty `id`. Call it after the main content has been set.
    pub fn add_oob(&mut self, req: &Request<'_>, el: Element) -> Result<(), Error> {
        let res = self.live()?;
        // SAFETY: request and response are live; CWIST consumes el.
        rc(
            unsafe { sys::cwist_http_response_add_oob(req.raw().as_ptr(), res, el.into_raw()) },
            "cwist_http_response_add_oob",
        )
    }

    /// Redirects in a way both plain navigation and fragment clients
    /// follow: `HX-Redirect` with 200 for an htmx request, `303 See Other`
    /// with `Location` otherwise.
    pub fn html_redirect(&mut self, req: &Request<'_>, location: &str) -> Result<(), Error> {
        let location = cstr(location, "redirect location")?;
        let res = self.live()?;
        // SAFETY: request and response are live; the location is copied.
        rc(
            unsafe {
                sys::cwist_http_response_html_redirect(req.raw().as_ptr(), res, location.as_ptr())
            },
            "cwist_http_response_html_redirect",
        )
    }
}
