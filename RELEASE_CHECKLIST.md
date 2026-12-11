# Zwirl Release Checklist

This document outlines the steps to publish a new Zwirl release.

## Pre-Release Checklist

### 1. Verify CI Status
- [ ] All three platform jobs (Linux, macOS, Windows) are green on `main`
- [ ] TypeScript SDK tests pass
- [ ] Check GitHub Actions: https://github.com/averoe/zwirl/actions

### 2. Verify Files
- [x] `LICENSE` (Apache-2.0) is committed
- [x] `README.md` is up-to-date with current features
- [x] `THIRD_PARTY_NOTICES` lists all dependencies
- [ ] Version numbers match in:
  - `CMakeLists.txt` (project VERSION)
  - `sdk/typescript/package.json` (version field)

### 3. Version Bump (if needed)
If versions don't match the target release:
```bash
# Update CMakeLists.txt line 4
project(Zwirl VERSION 0.1.0 ...)

# Update sdk/typescript/package.json
"version": "0.1.0"

# Commit
git add CMakeLists.txt sdk/typescript/package.json
git commit -m "Bump version to 0.1.0"
git push origin main
```

## Release Process

### 1. Tag Pre-Release
```bash
git checkout main
git pull
git tag v0.1.0-rc1
git push origin v0.1.0-rc1
```

The release workflow will:
- Build binaries for Linux, macOS, and Windows
- Create a GitHub Release with all artifacts
- Generate SHA256SUMS file
- Mark as pre-release if tag contains `rc`, `alpha`, or `beta`

### 2. Verify Pre-Release
- [ ] Check GitHub Release has binaries for all three platforms
- [ ] Download and verify checksums match SHA256SUMS
- [ ] Test on a clean machine:
  ```bash
  # Download binary for your platform
  # Verify checksum
  sha256sum -c SHA256SUMS --ignore-missing  # Linux/macOS
  
  # Extract
  tar -xzf zwirl-linux-x64.tar.gz  # Linux
  tar -xzf zwirl-macos-x64.tar.gz  # macOS
  unzip zwirl-windows-x64.zip      # Windows
  
  # Test basic workflow
  ./zwirl init
  echo "test" > test.txt
  ./zwirl save "initial commit"
  ./zwirl history
  ./zwirl status
  ```

### 3. Publish npm Packages

**IMPORTANT:** npm versions cannot be republished once used. Test thoroughly before publishing without `--tag next`.

#### Create npm Packages

You'll need to create platform-specific packages and the main SDK. Here's the structure:

```
@zwirl/linux-x64/
├── package.json
└── bin/
    ├── zwirl
    └── zwirl-hub

@zwirl/macos-x64/
├── package.json
└── bin/
    ├── zwirl
    └── zwirl-hub

@zwirl/windows-x64/
├── package.json
└── bin/
    ├── zwirl.exe
    └── zwirl-hub.exe

@zwirl/sdk/
├── package.json (with optionalDependencies)
├── dist/
└── ...
```

#### Platform Package package.json Template
```json
{
  "name": "@zwirl/linux-x64",
  "version": "0.1.0",
  "description": "Zwirl native binaries for Linux x64",
  "os": ["linux"],
  "cpu": ["x64"],
  "license": "Apache-2.0",
  "files": ["bin/*"]
}
```

#### Publish Commands
```bash
# Login once
npm login

# Publish platform packages first with 'next' tag
cd platform-packages/linux-x64
npm publish --access public --tag next

cd ../macos-x64
npm publish --access public --tag next

cd ../windows-x64
npm publish --access public --tag next

# Update SDK package.json with optionalDependencies
cd ../../sdk/typescript
# Add optionalDependencies section:
# "@zwirl/linux-x64": "0.1.0",
# "@zwirl/macos-x64": "0.1.0",
# "@zwirl/windows-x64": "0.1.0"

npm publish --access public --tag next
```

### 4. Test npm Installation
```bash
# In a new directory
npm install @zwirl/sdk@next

# Verify agent is accessible
npx zwirl --version
```

### 5. Promote to Stable Release

If all tests pass:

```bash
# Tag stable version
git tag v0.1.0
git push origin v0.1.0

# Republish npm packages without 'next' tag
cd platform-packages/linux-x64
npm publish --access public

cd ../macos-x64
npm publish --access public

cd ../windows-x64
npm publish --access public

cd ../../sdk/typescript
npm publish --access public
```

### 6. Write Release Notes

Edit the GitHub Release to include:

**What's Working:**
- Local version control with automatic checkpointing
- Save/load state with execution and dependency tracking
- Multi-workspace DAG branching
- Three-way merge (line-based and structural)
- Git host integration (GitHub, GitLab, Codeberg)
- Local hub sync
- Browser-based editor support via SDK

**Known Limitations:**
- Networked hub sync is functional but not yet production-ready
- RBAC and audit logging implemented but not fully tested
- No Windows Named Pipe support yet (Unix domain sockets work)
- SDK browser cache needs more testing

**Coming Soon:**
- Production-ready networked hub
- Landing gate with build/test verification
- Enhanced structural merge for more languages
- Webhook notifications

### 7. Announce Release

- [ ] Pin the repository
- [ ] Add demo GIF or recording to README
- [ ] Post on:
  - Twitter/X
  - Hacker News (Show HN)
  - Reddit (r/programming, r/opensource)
  - Dev.to
  - Your blog/website

## Post-Release

### Monitor Issues
- Watch for installation issues
- Check npm download stats
- Respond to GitHub issues promptly

### Plan Next Release
- Review feedback
- Prioritize features based on user requests
- Update roadmap

## Rollback Procedure

If a critical bug is discovered:

1. **For Git releases:** Create a new patch version (v0.1.1) with the fix
2. **For npm:** Deprecate the broken version and publish a patch
   ```bash
   npm deprecate @zwirl/sdk@0.1.0 "Critical bug, please upgrade to 0.1.1"
   npm publish  # new version
   ```

## Notes

- Keep pre-releases for at least 48 hours before promoting to stable
- Test on all three platforms before promoting
- Document breaking changes clearly
- Semantic versioning: MAJOR.MINOR.PATCH
  - MAJOR: Breaking changes
  - MINOR: New features (backward compatible)
  - PATCH: Bug fixes
