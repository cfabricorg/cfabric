use iocraft::prelude::*;

fn main() {
    let mut title_props = TextProps::default();
    title_props.content = String::from("Hello from iocraft!");
    let title = Element::<Text> {
        key: ElementKey::new("title"),
        props: title_props,
    };

    let mut body_props = TextProps::default();
    body_props.content = String::from("Manual element API works");
    let body = Element::<Text> {
        key: ElementKey::new("body"),
        props: body_props,
    };

    let mut view_props = ViewProps::default();
    view_props.border_style = BorderStyle::Round;
    view_props.children = vec![title.into_any(), body.into_any()];

    let mut view = Element::<View> {
        key: ElementKey::new("root"),
        props: view_props,
    };

    let canvas = view.render(None);
    let output = canvas.get_text(0, 0, canvas.width(), canvas.height());
    println!("{}", output);
}
