async function main() {
    return {
        mainText: "Garlic SaveHub",
        secondaryText: "PS5 Save Library & PC Converter (FW 13.60)",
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
