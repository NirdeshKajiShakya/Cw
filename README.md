# Folder Organizer (OpenRouter Edition)

Command-line C tool that scans a folder (depth 1) and asks an OpenRouter free model for a suggested organization plan.

## Requirements
- C11 compiler
- libcurl
- cJSON

## Install Dependencies

### Ubuntu/Debian
```
sudo apt-get update
sudo apt-get install -y libcurl4-openssl-dev libcjson-dev
```

### macOS (Homebrew)
```
brew install curl cjson
```

### Windows (vcpkg)
```
vcpkg install curl cjson
```

## Build

### Linux/macOS
```
make
```

### Windows (MinGW)
```
make windows
```

## Usage

1. Copy .env.example to .env and add your key:
```
OPENROUTER_API_KEY=sk-or-v1-...
```

2. Run the program:
```
./folder_organizer
```

3. Follow the prompts to choose a model and recommendation task.

## Notes
- The .env file must be in the same directory as the binary.
- Browse available free models: https://openrouter.ai/models
