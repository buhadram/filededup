# Intelligent File Deduplication & Metadata-Based File Management

CLI tools (C++) connected via JSON manifests.

## Build

```bash
cmake -S . -B build
cmake --build build
```

## Tools

- `build/filededup <roots...> --output file_inventory.json`
- `build/metadata_extractor --input file_inventory.json --output file_metadata.json`
- `build/duplicate_detector --inventory file_inventory.json --metadata file_metadata.json --output duplicate_groups.json`
- `build/duplicate_evaluator --groups duplicate_groups.json --inventory file_inventory.json --metadata file_metadata.json --config config/scoring_rules.json --output duplicate_recommendations.json`
- `build/file_organizer --inventory file_inventory.json --recommendations duplicate_recommendations.json --review-root File_Review --output file_operations.json [--dry-run]`
- `build/file_renamer --input file_inventory.json --metadata file_metadata.json [--output rename_operations.json] [--lowercase]`
- `build/reporter --inventory ... --metadata ... --groups ... --recommendations ... --operations ... --renames ...`

## Metadata display

```bash
python3 tools/display_metadata.py --input file_metadata.json
```
