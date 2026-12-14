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
        let Some(path) = worktree.which("jaco") else {
            return Err("jaco was not found on PATH; build it and put it on PATH".to_string());
        };
        Ok(zed::Command {
            command: path,
            args: vec!["lsp".to_string()],
            env: worktree.shell_env(),
        })
    }
}

zed::register_extension!(JacoExtension);
