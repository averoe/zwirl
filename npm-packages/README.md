# Zwirl npm Package Publishing

This directory contains templates for platform-specific npm packages.

## Setup Before Publishing

1. **Extract binaries from GitHub Release:**
   ```bash
   # Download from GitHub Release
   # Extract Linux
   tar -xzf zwirl-linux-x64.tar.gz
   cp zwirl zwirl-hub linux-x64/bin/
   chmod +x linux-x64/bin/*
   
   # Extract macOS
   tar -xzf zwirl-macos-x64.tar.gz
   cp zwirl zwirl-hub macos-x64/bin/
   chmod +x macos-x64/bin/*
   
   # Extract Windows
   unzip zwirl-windows-x64.zip
   cp zwirl.exe zwirl-hub.exe windows-x64/bin/
   ```

2. **Update repository URL in all package.json files:**
   ```bash
   # Replace "yourusername" with actual GitHub username/org
   sed -i 's/yourusername/averoe/g' */package.json
   ```

3. **Update SDK package.json with optionalDependencies:**
   ```json
   "optionalDependencies": {
     "@zwirl/linux-x64": "0.1.0",
     "@zwirl/macos-x64": "0.1.0",
     "@zwirl/windows-x64": "0.1.0"
   }
   ```

## Publishing

```bash
# Login once
npm login

# Publish platform packages FIRST
cd linux-x64 && npm publish --access public --tag next && cd ..
cd macos-x64 && npm publish --access public --tag next && cd ..
cd windows-x64 && npm publish --access public --tag next && cd ..

# Then publish SDK (which depends on them)
cd ../sdk/typescript && npm publish --access public --tag next
```

## Testing

```bash
# In a fresh directory
npm install @zwirl/sdk@next
npx zwirl --version
npx zwirl init
```

## Promoting to Stable

Once tested, republish without `--tag next`:

```bash
cd linux-x64 && npm publish --access public && cd ..
cd macos-x64 && npm publish --access public && cd ..
cd windows-x64 && npm publish --access public && cd ..
cd ../sdk/typescript && npm publish --access public
```
