struct Error;
enum ParseResult<T> {
    Special,
    Ok(T),
    Err(Error),
}
impl<T> ParseResult<T> {
    fn and_then<U>(self, mut then: impl FnMut(T) -> ParseResult<U>) -> ParseResult<U> {
        match self {
            ParseResult::Special => ParseResult::Special,
            ParseResult::Ok(t) => then(t),
            ParseResult::Err(err) => ParseResult::Err(err),
        }
    }
}
fn from_low_args(x: i32) -> Result<i32, Error> {
    if x > 0 { Ok(x) } else { Err(Error) }
}
fn parse_low() -> ParseResult<i32> { ParseResult::Ok(1) }
fn parse() -> ParseResult<i32> {
    parse_low().and_then(|low| match from_low_args(low) {
        Ok(hi) => ParseResult::Ok(hi),
        Err(err) => ParseResult::Err(err),
    })
}
fn main() {}
