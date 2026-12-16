use zed_extension_api as zed;

struct JacoExtension;

impl zed::Extension for JacoExtension {
    fn new() -> Self {
        JacoExtension
    }

    fn language_server_command(
        &mut self,
        _language_server_id: &zed::LanguageServerId,
        worktree: &zed::Worktree,
    ) -> zed::Result<zed::Command> {
        let env = worktree.shell_env();
        // the standalone `jaco-lsp` executable is preferred; `jaco lsp` is
        // the same server behind the compiler's subcommand
        if let Some(path) = worktree.which("jaco-lsp") {
            return Ok(zed::Command {
                command: path,
                args: Vec::new(),
                env,
            });
        }
        if let Some(path) = worktree.which("jaco") {
            return Ok(zed::Command {
                command: path,
                args: vec!["lsp".to_string()],
                env,
            });
        }
        Err("neither jaco-lsp nor jaco was found on PATH; build Jaco and put it on PATH \
             (see the Jaco README)"
            .to_string())
    }
}

zed::register_extension!(JacoExtension);
