package main

import (
	"bufio"
	"encoding/json"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"strings"
	"time"
)

const postsDir = "/home/lecaseus/selfhosted/www/content/posts"
const notesPath = "/home/lecaseus/selfhosted/www/content/posts/notes.json"

var allowedLevels = map[string]bool{
	"info": true,
	"warn": true,
	"note": true,
	// NOTE: add a new level here, then add a matching .entry-row .lvl[data-lvl="..."] rule in styles.css as needed
}

type noteEntry struct {
	Ts   string   `json:"ts"`
	Lvl  string   `json:"lvl"`
	Msg  string   `json:"msg"`
	Tags []string `json:"tags"`
}

var (
	nonAlnumSpace = regexp.MustCompile(`[^a-z0-9\s]`)
	whitespace    = regexp.MustCompile(`\s+`)
	extraDashes   = regexp.MustCompile(`-+`)
	singleQuote   = regexp.MustCompile(`'`)
)

func main() {
	if len(os.Args) < 2 {
		usage()
		os.Exit(1)
	}

	var err error
	switch os.Args[1] {
	case "publish":
		if len(os.Args) != 3 {
			usage()
			os.Exit(1)
		}
		err = run(os.Args[2])
	case "note":
		err = runNote(os.Args[2:])
	default:
		usage()
		os.Exit(1)
	}

	if err != nil {
		fmt.Fprintln(os.Stderr, "error:", err)
		os.Exit(1)
	}
}

func usage() {
	fmt.Fprintln(os.Stderr, "usage:")
	fmt.Fprintln(os.Stderr, "  publish publish <path-to-md-file-in-posts-dir>")
	fmt.Fprintln(os.Stderr, "  publish note --lvl=<level> [--tags=a,b] <message>")
}

func runNote(args []string) error {
	fs := flag.NewFlagSet("note", flag.ExitOnError)
	lvl := fs.String("lvl", "note", "note level — must match a styled level")
	tagsRaw := fs.String("tags", "", "comma-separated tags")
	if err := fs.Parse(args); err != nil {
		return err
	}

	message := strings.TrimSpace(strings.Join(fs.Args(), " "))
	if message == "" {
		return fmt.Errorf("message can't be empty")
	}

	if !allowedLevels[*lvl] {
		return fmt.Errorf("lvl %q not recognized — allowed: %s", *lvl, strings.Join(allowedLevelNames(), ", "))
	}

	entry := noteEntry{
		Ts:   time.Now().Format("2006-01-02 15:04"),
		Lvl:  *lvl,
		Msg:  message,
		Tags: splitTags(*tagsRaw),
	}

	return prependNote(entry)
}

func allowedLevelNames() []string {
	names := make([]string, 0, len(allowedLevels))
	for name := range allowedLevels {
		names = append(names, name)
	}
	sort.Strings(names)
	return names
}

func prependNote(entry noteEntry) error {
	raw, err := os.ReadFile(notesPath)
	if err != nil {
		return fmt.Errorf("reading %s: %w", notesPath, err)
	}

	var entries []noteEntry
	if err := json.Unmarshal(raw, &entries); err != nil {
		return fmt.Errorf("parsing %s: %w", notesPath, err)
	}

	entries = append([]noteEntry{entry}, entries...)

	out, err := json.MarshalIndent(entries, "", "  ")
	if err != nil {
		return fmt.Errorf("encoding notes: %w", err)
	}
	out = append(out, '\n')

	if err := writeAtomic(notesPath, string(out)); err != nil {
		return fmt.Errorf("writing %s: %w", notesPath, err)
	}

	fmt.Printf("note added\n  lvl: %s\n  ts: %s\n", entry.Lvl, entry.Ts)
	return nil
}

func run(inputPath string) error {
	absPath, err := filepath.Abs(inputPath)
	if err != nil {
		return fmt.Errorf("resolving path: %w", err)
	}

	if filepath.Dir(absPath) != postsDir {
		return fmt.Errorf("%s is not directly inside %s", absPath, postsDir)
	}

	if filepath.Ext(absPath) != ".md" {
		return fmt.Errorf("%s is not a .md file", absPath)
	}

	if _, err := os.Stat(absPath); err != nil {
		return fmt.Errorf("file not found: %w", err)
	}

	title := strings.TrimSuffix(filepath.Base(absPath), ".md")
	slug := slugify(title)
	newPath := filepath.Join(postsDir, slug+".md")

	if newPath != absPath {
		if _, err := os.Stat(newPath); err == nil {
			return fmt.Errorf("slug %q already exists at %s — rename the file or resolve the collision", slug, newPath)
		}
	}

	summary := prompt("summary: ")
	tags := splitTags(prompt("tags (comma-separated): "))

	body, err := os.ReadFile(absPath)
	if err != nil {
		return fmt.Errorf("reading %s: %w", absPath, err)
	}

	date := time.Now().Format("2006-01-02T15:04:05-07:00")
	frontmatter := buildFrontmatter(title, slug, date, summary, tags)
	content := frontmatter + string(body)

	if err := writeAtomic(newPath, content); err != nil {
		return fmt.Errorf("writing %s: %w", newPath, err)
	}

	if newPath != absPath {
		if err := os.Remove(absPath); err != nil {
			return fmt.Errorf("wrote %s, but removing the old file %s failed: %w", newPath, absPath, err)
		}
	}

	fmt.Printf("published %q\n  slug: %s\n  file: %s\n  date: %s\n", title, slug, newPath, date)
	return nil
}

func slugify(title string) string {
	lower := strings.ToLower(title)
	stripped := nonAlnumSpace.ReplaceAllString(lower, "")
	dashed := whitespace.ReplaceAllString(stripped, "-")
	collapsed := extraDashes.ReplaceAllString(dashed, "-")
	return strings.Trim(collapsed, "-")
}

func buildFrontmatter(title, slug, date, summary string, tags []string) string {
	var b strings.Builder
	b.WriteString("---\n")
	fmt.Fprintf(&b, "title: %s\n", title)
	fmt.Fprintf(&b, "date: '%s'\n", date)
	fmt.Fprintf(&b, "slug: %s\n", slug)
	fmt.Fprintf(&b, "summary: '%s'\n", yamlSingleQuoteEscape(summary))
	b.WriteString("tags:\n")
	for _, tag := range tags {
		fmt.Fprintf(&b, "- %s\n", tag)
	}
	b.WriteString("---\n\n")
	return b.String()
}

func yamlSingleQuoteEscape(value string) string {
	return singleQuote.ReplaceAllString(value, "''")
}

func prompt(label string) string {
	fmt.Print(label)
	scanner := bufio.NewScanner(os.Stdin)
	scanner.Scan()
	return strings.TrimSpace(scanner.Text())
}

func splitTags(raw string) []string {
	if raw == "" {
		return []string{}
	}
	parts := strings.Split(raw, ",")
	tags := make([]string, 0, len(parts))
	for _, p := range parts {
		trimmed := strings.TrimSpace(p)
		if trimmed != "" {
			tags = append(tags, trimmed)
		}
	}
	return tags
}

func writeAtomic(path, content string) error {
	tmpPath := path + ".tmp"
	if err := os.WriteFile(tmpPath, []byte(content), 0644); err != nil {
		return err
	}
	return os.Rename(tmpPath, path)
}
