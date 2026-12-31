struct ConfigError;
trait Sink {
    type Error;
    fn error_config(e: ConfigError) -> Self::Error;
}
struct Searcher;
impl Searcher {
    fn check_config(&self) -> Result<(), ConfigError> { Ok(()) }
    fn search<S: Sink>(&mut self) -> Result<(), S::Error> {
        self.check_config().map_err(S::Error::error_config)?;
        Ok(())
    }
}
struct MySink;
impl Sink for MySink {
    type Error = ConfigError;
    fn error_config(e: ConfigError) -> ConfigError { e }
}
fn f() -> Result<(), ConfigError> {
    let mut s = Searcher;
    s.search::<MySink>()
}
fn main() {}
