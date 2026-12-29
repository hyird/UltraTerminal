#include <iostream>
#include <string>

#include "platform/windows/installer.schema.h"

int main() {
    using namespace ultraterimal::agent;
    const std::string code(64, 'b');
    const auto command = "powershell -NoProfile -c \"irm 'https://console.example:8443/api/install.ps1?code=" + code + "' | iex\"";
    if (installerCode(" \t" + command + "\r\n") != code || installerCode(code) != code) {
        return 1;
    }
    if (!installerCode(command + "; echo unexpected").empty() || !installerCode("https://console.example/api/install.ps1?code=" + code).empty() ||
        !installerCode("powershell -NoProfile -c \"irm 'https://console.example/api/install.ps1?device=d-" + code + "' | iex\"").empty() ||
        !installerCode(std::string(64, 'F')).empty() || !installerCode(code.substr(1)).empty() || !installerCode(code + "0").empty()) {
        return 2;
    }
    const auto settings = decodeInstallerSettings("gateway.example|192.0.2.1|65535|" + code);
    if (!settings || settings->host != "gateway.example" || settings->address != "192.0.2.1" || settings->port != "65535" || settings->code != code) {
        return 3;
    }
    const auto direct = decodeInstallerSettings("localhost||1|" + code);
    if (!direct || !direct->address.empty() || direct->host != "localhost") {
        return 4;
    }
    for (const auto* port : {"", "0", "-1", "65536", "443x", "443 ", "000443"}) {
        const auto invalid = decodeInstallerSettings(std::string("gateway.example||") + port + "|" + code);
        if (invalid || invalid.error() != InstallerError::kPort) {
            return 5;
        }
    }
    for (const auto* host : {"", "https://example.org", "gateway:443", "gate way", "x..y", "-gateway", "a/../b", "example.org\r\n"}) {
        const auto invalid = decodeInstallerSettings(std::string(host) + "||443|" + code);
        if (invalid || invalid.error() != InstallerError::kHost) {
            return 6;
        }
    }
    const auto address = decodeInstallerSettings("gateway.example|host:7443|7443|" + code);
    if (address || address.error() != InstallerError::kAddress || decodeInstallerSettings("gateway.example||7443|" + command) ||
        decodeInstallerSettings("gateway.example||7443|" + code + "|other") || decodeInstallerSettings("gateway.example|7443|" + code)) {
        return 7;
    }
    std::cout << "MSI enrollment and endpoint validation passed\n";
}
