# Intelligent File Deduplication & Metadata-Based File Management

CLI tools (C++) connected via JSON manifests.

## Build

```bash
cmake -S . -B build
cmake --build build
```

## Tools and parameters

### 1. File Scanner (`build/filededup`)

```bash
./build/filededup [roots...] [--output file_inventory.json]
```

- `roots...` — directories to scan (default: current directory)
- `--output, --out` — output inventory path (default: `file_inventory.json`)

### 2. Metadata Extractor (`build/metadata_extractor`)

```bash
./build/metadata_extractor [--input file_inventory.json] [--output file_metadata.json]
```

- `--input` — input inventory (default: `file_inventory.json`)
- `--output, --out` — output metadata path (default: `file_metadata.json`)

### 3. Duplicate Detector (`build/duplicate_detector`)

```bash
./build/duplicate_detector [--inventory file_inventory.json] [--metadata file_metadata.json] [--output duplicate_groups.json] [options]
```

- `--inventory, --input` — input inventory (default: `file_inventory.json`)
- `--metadata` — metadata manifest (default: `file_metadata.json`)
- `--output` — output groups path (default: `duplicate_groups.json`)
- `--threads N`, `--exact-only`, `--no-exact`, `--no-images`, `--no-videos`, `--no-audio`

### 4. Duplicate Evaluator (`build/duplicate_evaluator`)

```bash
./build/duplicate_evaluator --groups duplicate_groups.json --inventory file_inventory.json --metadata file_metadata.json [--config config/scoring_rules.json] [--output duplicate_recommendations.json]
```

### 5. File Organizer (`build/file_organizer`)

```bash
./build/file_organizer --inventory file_inventory.json --recommendations duplicate_recommendations.json --review-root File_Review --output file_operations.json [--dry-run]
```

### 6. File Renamer (`build/file_renamer`)

```bash
./build/file_renamer --input file_inventory.json --metadata file_metadata.json [--output rename_operations.json] [--lowercase]
```

### 7. Reporter (`build/reporter`)

```bash
./build/reporter --inventory file_inventory.json --metadata file_metadata.json --groups duplicate_groups.json --recommendations duplicate_recommendations.json --operations file_operations.json --renames rename_operations.json
```

## Metadata display

```bash
python3 tools/display_metadata.py --input file_metadata.json [--limit N]
```
