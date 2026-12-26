#pragma once

// Both extension administrators run this fixed operation in their own manager.
// The request is a JSON string literal produced by the host, never page script.
inline constexpr char kSXExtensionDetails[] = R"JS(
async request => {
    const {id, access, bindings, host} = JSON.parse(request);
    const api = chrome.developerPrivate;
    const read = async () => {
        const list = await api.getExtensionsInfo({includeDisabled:true});
        const item = list.find(entry => entry.id === id);
        if (!item) throw new Error("Extension is no longer installed.");
        return item;
    };
    let item = await read();
    if (host && access) {
        const permissions = item.permissions?.runtimeHostPermissions;
        if (!permissions || permissions.hostAccess === "ON_ALL_SITES")
            throw new Error("Change the default to Ask before editing individual websites.");
        const site = "*://" + host + "/*";
        const matches = await api.getMatchingExtensionsForSite(site);
        if (!matches.some(entry => entry.id === id)) throw new Error("This website was not requested by the extension.");
        await api.updateSiteAccess(site, [{id, siteAccess:access === "ON_CLICK" ? "ON_CLICK" : "ON_SPECIFIC_SITES"}]);
    } else if (access) {
        await api.updateExtensionConfiguration({extensionId:id, hostAccess:access});
    }
    for (const [name, key] of bindings) {
        if (!item.commands.some(command => command.name === name))
            throw new Error("This shortcut is unavailable.");
        await api.updateExtensionCommand({extensionId:id, commandName:name, keybinding:key});
    }
    if (access || bindings.length) item = await read();
    return {
        access:item.permissions?.runtimeHostPermissions?.hostAccess || "",
        hosts:item.permissions?.runtimeHostPermissions?.hosts || [],
        bindings:item.commands.map(({name,keybinding}) => [name,keybinding])
    };
}
)JS";
