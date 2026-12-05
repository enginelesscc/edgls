"""Package the local EDG client and its vendored LSP dependencies as a VSIX."""
from pathlib import Path
import zipfile

extension = Path(__file__).resolve().parent
destination = extension / 'edg-language-client-0.0.4.vsix'
dependencies = extension / 'node_modules'
if not (dependencies / 'vscode-languageclient' / 'package.json').is_file():
    raise SystemExit('Install the locked dependencies with npm ci before packaging.')
files = [extension / 'extension.js', extension / 'package.json']
files += sorted(p for p in dependencies.rglob('*') if p.is_file() and p.name != '.package-lock.json')
extensions = {path.suffix.lower()[1:] for path in files if path.suffix}
extensions.update(('xml', 'vsixmanifest'))
content_types = ('<?xml version="1.0" encoding="utf-8"?>\n'
                 '<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">\n' +
                 ''.join(f'<Default Extension="{ext}" ContentType="application/octet-stream"/>\n'
                         for ext in sorted(extensions)) + '</Types>\n')
manifest = '''<?xml version="1.0" encoding="utf-8"?>
<PackageManifest Version="2.0.0" xmlns="http://schemas.microsoft.com/developer/vsx-schema/2011">
  <Metadata>
    <Identity Language="en-US" Id="edg-language-client" Version="0.0.4" Publisher="local-edg" />
    <DisplayName>EDG Language Client</DisplayName>
    <Description xml:space="preserve">Local client for the experimental EDG language server.</Description>
    <Categories>Programming Languages</Categories>
    <Properties>
      <Property Id="Microsoft.VisualStudio.Code.Engine" Value="^1.82.0" />
      <Property Id="Microsoft.VisualStudio.Code.ExtensionKind" Value="workspace" />
      <Property Id="Microsoft.VisualStudio.Code.ExecutesCode" Value="true" />
    </Properties>
  </Metadata>
  <Installation><InstallationTarget Id="Microsoft.VisualStudio.Code" /></Installation>
  <Dependencies />
  <Assets><Asset Type="Microsoft.VisualStudio.Code.Manifest" Path="extension/package.json" Addressable="true" /></Assets>
</PackageManifest>
'''
with zipfile.ZipFile(destination, 'w', compression=zipfile.ZIP_DEFLATED) as vsix:
    vsix.writestr('[Content_Types].xml', content_types)
    vsix.writestr('extension.vsixmanifest', manifest)
    for path in files:
        vsix.write(path, 'extension/' + path.relative_to(extension).as_posix())
print('Packaged local EDG VS Code extension:', destination)
