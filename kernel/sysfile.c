//
// File-system system calls.
// Mostly argument checking, since we don't trust
// user code, and calls into file.c and fs.c.
//

#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "stat.h"
#include "spinlock.h"
#include "proc.h"
#include "fs.h"
#include "sleeplock.h"
#include "file.h"
#include "fcntl.h"

// Fetch the nth word-sized system call argument as a file descriptor
// and return both the descriptor and the corresponding struct file.
static int
argfd(int n, int *pfd, struct file **pf)
{
  int fd;
  struct file *f;

  argint(n, &fd);
  if (fd < 0 || fd >= NOFILE || (f = myproc()->ofile[fd]) == 0)
    return -1;
  if (pfd)
    *pfd = fd;
  if (pf)
    *pf = f;
  return 0;
}

// Allocate a file descriptor for the given file.
// Takes over file reference from caller on success.
static int
fdalloc(struct file *f)
{
  int fd;
  struct proc *p = myproc();

  for (fd = 0; fd < NOFILE; fd++) {
    if (p->ofile[fd] == 0) {
      p->ofile[fd] = f;
      return fd;
    }
  }
  return -1;
}

uint64
sys_dup(void)
{
  struct file *f;
  int fd;

  if (argfd(0, 0, &f) < 0)
    return -1;
  if ((fd = fdalloc(f)) < 0)
    return -1;
  filedup(f);
  return fd;
}

uint64
sys_read(void)
{
  struct file *f;
  int n;
  uint64 p;

  argaddr(1, &p);
  argint(2, &n);
  if (argfd(0, 0, &f) < 0)
    return -1;
  return fileread(f, p, n);
}

uint64
sys_write(void)
{
  struct file *f;
  int n;
  uint64 p;

  argaddr(1, &p);
  argint(2, &n);
  if (argfd(0, 0, &f) < 0)
    return -1;

  return filewrite(f, p, n);
}

uint64
sys_close(void)
{
  int fd;
  struct file *f;

  if (argfd(0, &fd, &f) < 0)
    return -1;
  myproc()->ofile[fd] = 0;
  fileclose(f);
  return 0;
}

uint64
sys_fstat(void)
{
  struct file *f;
  uint64 st; // user pointer to struct stat

  argaddr(1, &st);
  if (argfd(0, 0, &f) < 0)
    return -1;
  return filestat(f, st);
}

// Create the path new as a link to the same inode as old.
uint64
sys_link(void)
{
  char name[DIRSIZ], new[MAXPATH], old[MAXPATH];
  struct inode *dp, *ip;

  if (argstr(0, old, MAXPATH) < 0 || argstr(1, new, MAXPATH) < 0)
    return -1;

  begin_op();
  if ((ip = namei(old)) == 0) {
    end_op();
    return -1;
  }

  ilock(ip);
  if (ip->type == T_DIR) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  if (ip->nlink >= NLINK_MAX) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  ip->nlink++;
  iupdate(ip);
  iunlock(ip);

  if ((dp = nameiparent(new, name)) == 0)
    goto bad;
  ilock(dp);
  // dp may have been unlinked while we resolved it; linking into an
  // orphaned directory leaks ip (itrunc discards the record without
  // dropping ip->nlink).  create() has the same guard.
  if (dp->nlink == 0) {
    iunlockput(dp);
    goto bad;
  }
  if (dp->dev != ip->dev || dirlink(dp, name, ip->inum) < 0) {
    iunlockput(dp);
    goto bad;
  }
  iunlockput(dp);
  iput(ip);

  end_op();

  return 0;

bad:
  ilock(ip);
  ip->nlink--;
  iupdate(ip);
  iunlockput(ip);
  end_op();
  return -1;
}

// Is the directory dp empty except for "." and ".." ?
static int
isdirempty(struct inode *dp)
{
  int off;
  struct dirent de;

  for (off = 2 * sizeof(de); off < dp->size; off += sizeof(de)) {
    if (readi(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
      panic("isdirempty: readi");
    if (de.inum != 0)
      return 0;
  }
  return 1;
}

uint64
sys_unlink(void)
{
  struct inode *ip, *dp;
  struct dirent de;
  char name[DIRSIZ], path[MAXPATH];
  uint off;

  if (argstr(0, path, MAXPATH) < 0)
    return -1;

  begin_op();
  if ((dp = nameiparent(path, name)) == 0) {
    end_op();
    return -1;
  }

  ilock(dp);

  // Cannot unlink "." or "..".
  if (namecmp(name, ".") == 0 || namecmp(name, "..") == 0)
    goto bad;

  if ((ip = dirlookup(dp, name, &off)) == 0)
    goto bad;
  ilock(ip);

  if (ip->nlink < 1)
    panic("unlink: nlink < 1");
  if (ip->type == T_DIR && !isdirempty(ip)) {
    iunlockput(ip);
    goto bad;
  }

  memset(&de, 0, sizeof(de));
  if (writei(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
    panic("unlink: writei");
  if (ip->type == T_DIR) {
    dp->nlink--;
    iupdate(dp);
  }
  iunlockput(dp);

  ip->nlink--;
  iupdate(ip);
  iunlockput(ip);

  end_op();

  return 0;

bad:
  iunlockput(dp);
  end_op();
  return -1;
}

static struct inode *
create(char *path, short type, short major, short minor)
{
  struct inode *ip, *dp;
  char name[DIRSIZ];

  if ((dp = nameiparent(path, name)) == 0)
    return 0;

  ilock(dp);

  if (dp->nlink == 0) {
    iunlockput(dp);
    return 0;
  }

  // a new directory's ".." would push dp->nlink past its maximum
  if (type == T_DIR && dp->nlink >= NLINK_MAX) {
    iunlockput(dp);
    return 0;
  }

  if ((ip = dirlookup(dp, name, 0)) != 0) {
    iunlockput(dp);
    ilock(ip);
    if (type == T_FILE && (ip->type == T_FILE || ip->type == T_DEVICE))
      return ip;
    iunlockput(ip);
    return 0;
  }

  if ((ip = ialloc(dp->dev, type)) == 0) {
    iunlockput(dp);
    return 0;
  }

  ilock(ip);
  ip->major = major;
  ip->minor = minor;
  ip->nlink = 1;
  iupdate(ip);

  if (type == T_DIR) { // Create . and .. entries.
    // No ip->nlink++ for ".": avoid cyclic ref count.
    if (dirlink(ip, ".", ip->inum) < 0 || dirlink(ip, "..", dp->inum) < 0)
      goto fail;
  }

  if (dirlink(dp, name, ip->inum) < 0)
    goto fail;

  if (type == T_DIR) {
    // now that success is guaranteed:
    dp->nlink++; // for ".."
    iupdate(dp);
  }

  iunlockput(dp);

  return ip;

fail:
  // something went wrong. de-allocate ip.
  ip->nlink = 0;
  iupdate(ip);
  iunlockput(ip);
  iunlockput(dp);
  return 0;
}

uint64
sys_open(void)
{
  char path[MAXPATH];
  int fd, omode;
  struct file *f;
  struct inode *ip;
  int n;

  argint(1, &omode);
  if ((n = argstr(0, path, MAXPATH)) < 0)
    return -1;

  begin_op();

  if (omode & O_CREATE) {
    ip = create(path, T_FILE, 0, 0);
    if (ip == 0) {
      end_op();
      return -1;
    }
  } else {
    if ((ip = namei(path)) == 0) {
      end_op();
      return -1;
    }
    ilock(ip);
    if (ip->type == T_DIR && omode != O_RDONLY) {
      iunlockput(ip);
      end_op();
      return -1;
    }
  }

  if (ip->type == T_DEVICE && (ip->major < 0 || ip->major >= NDEV)) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  if ((f = filealloc()) == 0 || (fd = fdalloc(f)) < 0) {
    if (f)
      fileclose(f);
    iunlockput(ip);
    end_op();
    return -1;
  }

  if (ip->type == T_DEVICE) {
    f->type = FD_DEVICE;
    f->major = ip->major;
  } else {
    f->type = FD_INODE;
    f->off = 0;
  }
  f->ip = ip;
  f->readable = !(omode & O_WRONLY);
  f->writable = (omode & O_WRONLY) || (omode & O_RDWR);
  // Preserve append mode on the open-file entry for later writes.
  f->append = (omode & O_APPEND) != 0;

  if ((omode & O_TRUNC) && ip->type == T_FILE) {
    itrunc(ip);
  }

  iunlock(ip);
  end_op();

  return fd;
}

uint64
sys_mkdir(void)
{
  char path[MAXPATH];
  struct inode *ip;

  begin_op();
  if (argstr(0, path, MAXPATH) < 0 || (ip = create(path, T_DIR, 0, 0)) == 0) {
    end_op();
    return -1;
  }
  iunlockput(ip);
  end_op();
  return 0;
}

uint64
sys_mknod(void)
{
  struct inode *ip;
  char path[MAXPATH];
  int major, minor;

  begin_op();
  argint(1, &major);
  argint(2, &minor);
  if ((argstr(0, path, MAXPATH)) < 0 ||
      (ip = create(path, T_DEVICE, major, minor)) == 0) {
    end_op();
    return -1;
  }
  iunlockput(ip);
  end_op();
  return 0;
}

uint64
sys_chdir(void)
{
  char path[MAXPATH];
  struct inode *ip;
  struct proc *p = myproc();

  begin_op();
  if (argstr(0, path, MAXPATH) < 0 || (ip = namei(path)) == 0) {
    end_op();
    return -1;
  }
  ilock(ip);
  if (ip->type != T_DIR) {
    iunlockput(ip);
    end_op();
    return -1;
  }
  iunlock(ip);
  iput(p->cwd);
  end_op();
  p->cwd = ip;
  return 0;
}

uint64
sys_exec(void)
{
  char path[MAXPATH], *argv[MAXARG];
  int i;
  uint64 uargv, uarg;

  argaddr(1, &uargv);
  if (argstr(0, path, MAXPATH) < 0) {
    return -1;
  }
  memset(argv, 0, sizeof(argv));
  for (i = 0;; i++) {
    if (i >= NELEM(argv)) {
      goto bad;
    }
    if (fetchaddr(uargv + sizeof(uint64) * i, (uint64 *)&uarg) < 0) {
      goto bad;
    }
    if (uarg == 0) {
      argv[i] = 0;
      break;
    }
    argv[i] = kalloc();
    if (argv[i] == 0)
      goto bad;
    if (fetchstr(uarg, argv[i], PGSIZE) < 0)
      goto bad;
  }

  int ret = kexec(path, argv);

  for (i = 0; i < NELEM(argv) && argv[i] != 0; i++)
    kfree(argv[i]);

  return ret;

bad:
  for (i = 0; i < NELEM(argv) && argv[i] != 0; i++)
    kfree(argv[i]);
  return -1;
}

uint64
sys_pipe(void)
{
  uint64 fdarray; // user pointer to array of two integers
  struct file *rf, *wf;
  int fd0, fd1;
  struct proc *p = myproc();

  argaddr(0, &fdarray);
  if (pipealloc(&rf, &wf) < 0)
    return -1;
  fd0 = -1;
  if ((fd0 = fdalloc(rf)) < 0 || (fd1 = fdalloc(wf)) < 0) {
    if (fd0 >= 0)
      p->ofile[fd0] = 0;
    fileclose(rf);
    fileclose(wf);
    return -1;
  }
  if (copyout(p->pagetable, p->sz, fdarray, (char *)&fd0, sizeof(fd0)) < 0 ||
      copyout(p->pagetable, p->sz, fdarray + sizeof(fd0), (char *)&fd1,
              sizeof(fd1)) < 0) {
    p->ofile[fd0] = 0;
    p->ofile[fd1] = 0;
    fileclose(rf);
    fileclose(wf);
    return -1;
  }
  return 0;
}

// Serialize renames while checking and changing directory ancestry.
static struct sleeplock renamelock;

void
renameinit(void)
{
  initsleeplock(&renamelock, "rename");
}

// Return 1 when ancestor is dir or one of its parents, 0 when it is not,
// and -1 when the path to the root is invalid.
static int
rename_isancestor(struct inode *ancestor, struct inode *dir)
{
  struct inode *cur = idup(dir);
  struct inode *parent;

  for (int depth = 0; depth < FSSIZE; depth++) {
    ilock(cur);
    if (cur->type != T_DIR || cur->nlink == 0) {
      iunlockput(cur);
      return -1;
    }
    if (cur->dev == ancestor->dev && cur->inum == ancestor->inum) {
      iunlockput(cur);
      return 1;
    }
    if (cur->dev == ROOTDEV && cur->inum == ROOTINO) {
      iunlockput(cur);
      return 0;
    }
    parent = dirlookup(cur, "..", 0);
    iunlockput(cur);
    if (parent == 0)
      return -1;
    cur = parent;
  }

  // Bound the walk so a damaged directory cycle cannot loop forever.
  iput(cur);
  return -1;
}

uint64
sys_rename(void)
{
  char old[MAXPATH], new[MAXPATH];
  char oname[DIRSIZ], nname[DIRSIZ];
  struct inode *odp = 0, *ndp = 0, *ip = 0, *tp = 0;
  struct inode *first = 0, *second = 0, *found;
  struct dirent de, dotdot;
  uint ooff = 0, noff = 0;
  int result = -1, relation, source_dir, target_dir;
  int old_delta, new_delta;
  int parents_locked = 0, source_locked = 0, target_locked = 0;

  // Reject invalid user strings before starting a filesystem transaction.
  if (argstr(0, old, MAXPATH) < 0 || argstr(1, new, MAXPATH) < 0)
    return -1;

  begin_op();
  acquiresleep(&renamelock);

  // Resolve both parents before holding multiple inode locks.
  odp = nameiparent(old, oname);
  ndp = nameiparent(new, nname);
  if (odp == 0 || ndp == 0)
    goto done;
  if (odp->dev != ndp->dev ||
      namecmp(oname, ".") == 0 || namecmp(oname, "..") == 0 ||
      namecmp(nname, ".") == 0 || namecmp(nname, "..") == 0)
    goto done;

  // Lock ancestor parents first; order unrelated parents by inode number.
  if (odp == ndp) {
    first = odp;
  } else {
    relation = rename_isancestor(odp, ndp);
    if (relation < 0)
      goto done;
    if (relation == 1) {
      first = odp;
      second = ndp;
    } else {
      relation = rename_isancestor(ndp, odp);
      if (relation < 0)
        goto done;
      if (relation == 1) {
        first = ndp;
        second = odp;
      } else if (odp->inum < ndp->inum) {
        first = odp;
        second = ndp;
      } else {
        first = ndp;
        second = odp;
      }
    }
  }

  // Hold preliminary references while checking for ancestor moves.
  ilock(odp);
  if (odp->nlink == 0) {
    iunlock(odp);
    goto done;
  }
  ip = dirlookup(odp, oname, 0);
  iunlock(odp);
  if (ip == 0)
    goto done;

  ilock(ndp);
  if (ndp->nlink == 0) {
    iunlock(ndp);
    goto done;
  }
  tp = dirlookup(ndp, nname, 0);
  iunlock(ndp);

  ilock(ip);
  source_dir = ip->type == T_DIR;
  iunlock(ip);
  if (source_dir && rename_isancestor(ip, ndp) != 0)
    goto done;
  if (tp != 0) {
    ilock(tp);
    target_dir = tp->type == T_DIR;
    iunlock(tp);
    if (target_dir && rename_isancestor(tp, odp) != 0)
      goto done;
  }

  // Recheck both names after acquiring the parent locks in safe order.
  ilock(first);
  if (second != 0)
    ilock(second);
  parents_locked = 1;
  if (odp->nlink == 0 || ndp->nlink == 0)
    goto done;

  found = dirlookup(odp, oname, &ooff);
  if (found != ip) {
    if (found != 0)
      iput(found);
    goto done;
  }
  iput(found);

  found = dirlookup(ndp, nname, &noff);
  if (found != tp) {
    if (found != 0)
      iput(found);
    goto done;
  }
  if (found != 0)
    iput(found);

  // Two names for the same inode are a successful no-op.
  if (ip == tp) {
    result = 0;
    goto done;
  }

  // Parent locks protect entries while child metadata is checked.
  ilock(ip);
  source_locked = 1;
  if (tp != 0) {
    ilock(tp);
    target_locked = 1;
  }
  if (ip->nlink < 1 ||
      (ip->type != T_FILE && ip->type != T_DEVICE && ip->type != T_DIR) ||
      (tp != 0 && (tp->nlink < 1 ||
                   (tp->type != T_FILE && tp->type != T_DEVICE &&
                    tp->type != T_DIR))))
    goto done;

  source_dir = ip->type == T_DIR;
  target_dir = tp != 0 && tp->type == T_DIR;
  if (tp != 0 && source_dir != target_dir)
    goto done;
  if (target_dir && (tp->nlink != 1 || !isdirempty(tp)))
    goto done;

  // Check the parent link-count changes before modifying any entry.
  old_delta = source_dir && odp != ndp ? -1 : 0;
  new_delta = source_dir && odp != ndp ? 1 : 0;
  if (target_dir)
    new_delta--;
  if ((old_delta < 0 && odp->nlink < 2) ||
      (new_delta < 0 && ndp->nlink < 2) ||
      (new_delta > 0 && ndp->nlink >= NLINK_MAX))
    goto done;

  // Validate the moved directory's current parent pointer.
  if (source_dir && odp != ndp) {
    if (readi(ip, 0, (uint64)&dotdot, sizeof(dotdot), sizeof(dotdot)) !=
        sizeof(dotdot) ||
        namecmp(dotdot.name, "..") != 0 ||
        dotdot.inum != odp->inum)
      goto done;
  }

  // Add first so an allocation failure leaves the old name intact.
  if (tp == 0) {
    if (dirlink(ndp, nname, ip->inum) < 0)
      goto done;
  } else {
    // Reuse the destination slot when replacing an existing inode.
    if (readi(ndp, 0, (uint64)&de, noff, sizeof(de)) != sizeof(de))
      goto done;
    de.inum = ip->inum;
    if (writei(ndp, 0, (uint64)&de, noff, sizeof(de)) != sizeof(de))
      panic("rename: target dirent");
  }

  // Move a directory's ".." entry within the same transaction.
  if (source_dir && odp != ndp) {
    dotdot.inum = ndp->inum;
    if (writei(ip, 0, (uint64)&dotdot, sizeof(dotdot), sizeof(dotdot)) !=
        sizeof(dotdot))
      panic("rename: dotdot");
  }

  // Remove the old name without changing the moved inode's link count.
  memset(&de, 0, sizeof(de));
  if (writei(odp, 0, (uint64)&de, ooff, sizeof(de)) != sizeof(de))
    panic("rename: source dirent");

  if (tp != 0) {
    tp->nlink--;
    iupdate(tp);
  }
  if (old_delta != 0) {
    odp->nlink += old_delta;
    iupdate(odp);
  }
  if (new_delta != 0) {
    ndp->nlink += new_delta;
    iupdate(ndp);
  }
  result = 0;

done:
  // Release locks before references; iput may free a replaced inode.
  if (target_locked)
    iunlock(tp);
  if (source_locked)
    iunlock(ip);
  if (parents_locked) {
    if (second != 0)
      iunlock(second);
    iunlock(first);
  }
  if (tp != 0)
    iput(tp);
  if (ip != 0)
    iput(ip);
  if (ndp != 0)
    iput(ndp);
  if (odp != 0)
    iput(odp);
  end_op();
  releasesleep(&renamelock);
  return result;
}
