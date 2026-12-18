async function main() {
    return {
        mainText: "Garlic SaveHub",
        secondaryText: "Save Library & PC->PS5/PS4 Auto-Converter (v2.0.0)",
        onclick: async () => {
            await ApiClient.launchApp(window.workingDir + "/eboot.elf");
            return true;
        },
        options: [
            {
                text: "Launch background server only (--no-browser)",
                onclick: async () => {
                    await ApiClient.launchApp(window.workingDir + "/eboot.elf", ["--no-browser"]);
                    return true;
                }
            }
        ]
    };
}
